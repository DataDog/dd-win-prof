// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include <gtest/gtest.h>

#include <condition_variable>
#include <functional>
#include <future>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ScopedHandle.h"
#include "SdkCallbackScope.h"
#include "ThreadList.h"
#include "UiHangDetector.h"
#include "UiHangProvider.h"
#include "pch.h"

namespace {
const HWND kWindow = reinterpret_cast<HWND>(static_cast<uintptr_t>(0xC0DE0));
constexpr UINT kProbeMessage = 0xC0DE;

// bound for steps that complete at once when the detector behaves
constexpr auto kTimeout = std::chrono::seconds(10);

MSG Probe(uint64_t sessionId) {
  MSG msg{};
  msg.hwnd = kWindow;
  msg.message = kProbeMessage;
  msg.wParam = static_cast<WPARAM>(sessionId);
  return msg;
}

// A thread blocked in a wait, like a hung UI thread: the detector suspends it to
// capture its stack.
class HungThread {
 public:
  HungThread()
      : _ready(::CreateEventW(nullptr, TRUE, FALSE, nullptr)),
        _release(::CreateEventW(nullptr, TRUE, FALSE, nullptr)),
        _thread([this] { ::SignalObjectAndWait(_ready, _release, INFINITE, FALSE); }) {
    ::WaitForSingleObject(_ready, INFINITE);
  }

  ~HungThread() {
    ::SetEvent(_release);
    _thread.join();
  }

  DWORD Id() { return ::GetThreadId(_thread.native_handle()); }

  HANDLE DuplicateHandle() {
    HANDLE handle = nullptr;
    ::DuplicateHandle(
        ::GetCurrentProcess(),
        _thread.native_handle(),
        ::GetCurrentProcess(),
        &handle,
        0,
        FALSE,
        DUPLICATE_SAME_ACCESS
    );
    return handle;
  }

 private:
  ScopedHandle _ready;
  ScopedHandle _release;
  std::thread _thread;
};

class FakeRumView : public IRumViewContextProvider {
 public:
  void Set(const std::string& view) {
    std::lock_guard<std::mutex> lock(_mutex);
    _view = view;
  }

  bool GetCurrentViewContext(RumViewContext& context) const override {
    std::lock_guard<std::mutex> lock(_mutex);
    context = {_view, _view};
    return true;
  }

  bool TrySnapshotCurrentView(RumViewContext& context) const override {
    std::unique_lock lock(_mutex, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    context = {_view, _view};
    return true;
  }

  std::unique_lock<std::mutex> LockView() { return std::unique_lock(_mutex); }

 private:
  mutable std::mutex _mutex;
  std::string _view;
};

// the hang samples of one profiling session
struct SessionProviders {
  SampleValueTypeProvider valueTypes;
  UiHangProvider hangs{valueTypes};

  std::vector<Sample> Drain() {
    std::vector<Sample> samples;
    hangs.MoveSamples(samples);
    return samples;
  }
};

struct HangCallbacks {
  using Events = std::vector<std::pair<uint64_t, uint32_t>>;
  Events events;
  std::vector<DWORD> threads;
  std::function<void()> onEvent;

  static void DD_WIN_PROF_CALL Record(uint64_t id, uint32_t event, void* context) {
    auto& callbacks = *static_cast<HangCallbacks*>(context);
    callbacks.events.emplace_back(id, event);
    callbacks.threads.push_back(::GetCurrentThreadId());
    if (callbacks.onEvent) {
      callbacks.onEvent();
    }
  }
};

struct PauseWatchdog {
  std::promise<void> entered;
  std::promise<void> release;
  std::future<void> entry = entered.get_future();
  std::future<void> resume = release.get_future();

  void Pause() {
    entered.set_value();
    EXPECT_EQ(resume.wait_for(kTimeout), std::future_status::ready);
  }
};
}  // namespace

class UiHangDetectorSessionTests : public ::testing::Test {
 protected:
  // A manual clock and a watchdog that runs one loop iteration per tick granted by the
  // test. Hook notifications are delivered by the test thread.
  class FakeRuntime final : public IUiHangDetectorRuntime {
   public:
    explicit FakeRuntime(DWORD uiThreadId) : _uiThreadId(uiThreadId) {}

    ~FakeRuntime() {
      std::lock_guard<std::mutex> lock(_mutex);
      _isReleasingAll = true;
      _changed.notify_all();
    }

    void SetTime(std::chrono::milliseconds now) {
      std::lock_guard<std::mutex> lock(_mutex);
      _now = now;
    }

    // lets the watchdog run one loop iteration and waits until it waits again
    void RunTick(bool waitForNext = true) {
      std::unique_lock<std::mutex> lock(_mutex);
      if (!WaitLocked(lock, "watchdog wait", [&] { return _waiting > 0; })) {
        return;
      }
      size_t waitCount = _waitCount;
      ++_ticks;
      _changed.notify_all();
      if (waitForNext) {
        WaitLocked(lock, "watchdog tick", [&] {
          return _waitCount > waitCount && _waiting > 0;
        });
      }
    }

    bool WaitForStopSignal() {
      std::unique_lock lock(_mutex);
      return WaitLocked(lock, "stop signal", [&] { return !_signaled.empty(); });
    }

    // runs while Stop() removes the hook, once the watchdog has exited
    void OnRemoveHook(std::function<void()> action) {
      std::lock_guard<std::mutex> lock(_mutex);
      _onRemoveHook = std::move(action);
    }

    // delivers a message as the hooked thread's message loop would, also after the
    // hook was removed
    void Deliver(const MSG& message) {
      MessageCallback onMessage = nullptr;
      {
        std::lock_guard<std::mutex> lock(_mutex);
        onMessage = _onMessage;
      }
      ASSERT_NE(onMessage, nullptr);
      onMessage(message);
    }

    std::vector<MSG> Posts() {
      std::lock_guard<std::mutex> lock(_mutex);
      return _posts;
    }

    std::vector<std::string> Errors() {
      std::lock_guard<std::mutex> lock(_mutex);
      return _errors;
    }

    HANDLE CreateStopEvent() override {
      std::lock_guard<std::mutex> lock(_mutex);
      return reinterpret_cast<HANDLE>(++_nextHandle);
    }

    BOOL SetEvent(HANDLE hEvent) override {
      std::lock_guard<std::mutex> lock(_mutex);
      _signaled.insert(hEvent);
      _changed.notify_all();
      return TRUE;
    }

    DWORD WaitForSingleObject(HANDLE hHandle, DWORD) override {
      std::unique_lock<std::mutex> lock(_mutex);
      ++_waiting;
      ++_waitCount;
      _changed.notify_all();
      bool isWoken = WaitLocked(lock, "watchdog stop", [&] {
        return _signaled.count(hHandle) > 0 || _ticks > 0 || _isReleasingAll;
      });
      --_waiting;
      if (!isWoken || _signaled.count(hHandle) > 0 || _isReleasingAll) {
        return WAIT_OBJECT_0;
      }
      --_ticks;
      return WAIT_TIMEOUT;
    }

    BOOL CloseHandle(HANDLE) override { return TRUE; }
    BOOL IsWindow(HWND hWnd) override { return hWnd == kWindow; }

    DWORD GetWindowThreadProcessId(HWND, DWORD* pProcessId) override {
      *pProcessId = ::GetCurrentProcessId();
      return _uiThreadId;
    }

    bool InstallMessageHook(DWORD, MessageCallback onMessage) override {
      std::lock_guard<std::mutex> lock(_mutex);
      _onMessage = onMessage;
      return true;
    }

    bool RemoveMessageHook() override {
      std::function<void()> action;
      {
        std::lock_guard<std::mutex> lock(_mutex);
        action = std::exchange(_onRemoveHook, nullptr);
      }
      if (action) {
        action();
      }
      return true;
    }

    BOOL PostMessageW(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam) override {
      std::lock_guard<std::mutex> lock(_mutex);
      MSG msg{};
      msg.hwnd = hWnd;
      msg.message = message;
      msg.wParam = wParam;
      msg.lParam = lParam;
      _posts.push_back(msg);
      return TRUE;
    }

    std::unique_ptr<std::thread> StartThread(
        std::function<void()> threadProc
    ) override {
      return std::make_unique<std::thread>(std::move(threadProc));
    }

    std::chrono::nanoseconds GetHighPrecisionTimestamp() override {
      std::unique_lock lock(_mutex);
      auto now = _now;
      auto action = std::exchange(onTimestamp, nullptr);
      lock.unlock();
      if (action) action();
      return now;
    }

    // Set between ticks, while the watchdog is parked.
    std::function<void()> onTimestamp;
    std::function<void()> onCapture;
    bool failCapture = false;
    bool truncateStack = false;
    size_t captures = 0;
    bool CaptureThreadStack(
        const std::shared_ptr<ThreadInfo>& thread,
        uint64_t* frames,
        uint16_t& count,
        bool& truncated
    ) override {
      ++captures;
      if (auto action = std::exchange(onCapture, nullptr)) action();
      if (failCapture) return false;
      if (!truncateStack)
        return IUiHangDetectorRuntime::CaptureThreadStack(
            thread, frames, count, truncated
        );
      count = 3;
      frames[0] = 0x4321;
      frames[1] = 0x1234;
      frames[2] = 0x9999;
      truncated = true;
      return true;
    }

   private:
    template <typename Predicate>
    bool WaitLocked(
        std::unique_lock<std::mutex>& lock, const char* what, Predicate predicate
    ) {
      if (_changed.wait_for(lock, kTimeout, predicate)) {
        return true;
      }
      _errors.push_back(std::string("timed out waiting for ") + what);
      return false;
    }

    const DWORD _uiThreadId;
    std::mutex _mutex;
    std::condition_variable _changed;
    std::vector<std::string> _errors;
    std::chrono::nanoseconds _now{0};
    uintptr_t _nextHandle = 0x10000;
    std::set<HANDLE> _signaled;
    size_t _waiting = 0;
    size_t _waitCount = 0;
    size_t _ticks = 0;
    bool _isReleasingAll = false;
    MessageCallback _onMessage = nullptr;
    std::function<void()> _onRemoveHook;
    std::vector<MSG> _posts;
  };

  void SetUp() override {
    _previousValuesCount = Sample::ValuesCount;
    Sample::SetValuesCount(1);
    _threadList.AddThread(_uiThread.Id(), _uiThread.DuplicateHandle());
    _pThread = _threadList.GetThread(_uiThread.Id());
    ASSERT_NE(_pThread, nullptr);
    _rumView.Set("detected-view");
  }

  void TearDown() override {
    EXPECT_EQ(UiHangDetector::_instance.load(), nullptr);
    for (const std::string& error : _runtime.Errors()) {
      ADD_FAILURE() << error;
    }
    Sample::SetValuesCount(_previousValuesCount);
  }

  std::unique_ptr<UiHangDetector> MakeDetector(
      uint64_t sessionId, SessionProviders& providers
  ) {
    return std::unique_ptr<UiHangDetector>(new UiHangDetector(
        sessionId, kProbeMessage, &providers.hangs, &_rumView, _runtime
    ));
  }

  // monitors the window and posts the first probe at time base
  std::unique_ptr<UiHangDetector> StartDetector(
      uint64_t sessionId, SessionProviders& providers, std::chrono::milliseconds base
  ) {
    auto detector = MakeDetector(sessionId, providers);
    _runtime.SetTime(base);
    EXPECT_TRUE(detector->MonitorWindowHangs(kWindow, &_threadList));
    _runtime.RunTick();
    return detector;
  }

  // the probe stays unprocessed past the threshold: a hang is detected at base + 200ms
  void DetectHang(std::chrono::milliseconds base) {
    _runtime.SetTime(base + std::chrono::milliseconds(200));
    _runtime.RunTick();
    ASSERT_TRUE(_pThread->IsHangDetected());
  }

  static bool IsProbeObserved(const UiHangDetector& detector) {
    return detector._isProcessed.load();
  }

  static bool WaitForCallbackSlotToClear(UiHangDetector& detector) {
    // Inspect the gate instead of guessing when the unregister thread acquired it.
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    do {
      {
        std::lock_guard lock(detector._callbackMutex);
        if (detector._callback == nullptr) return true;
      }
      std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
  }

  static bool WaitForSamplerExclusion(const ThreadInfo& thread) {
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    do {
      if (thread._captureState.load(std::memory_order_acquire) &
          ThreadInfo::CallbackPending) {
        return true;
      }
      std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
  }

  // the hang marker is cleared and the session's references are released
  void ExpectSessionCleared(const UiHangDetector& detector) {
    EXPECT_FALSE(_pThread->IsHangDetected());
    EXPECT_EQ(_pThread->GetCurrentHangId(), 0u);
    EXPECT_EQ(detector._hangFrameCount, 0u);
    EXPECT_TRUE(detector._hangView.view_id.empty());
    EXPECT_EQ(detector._pThreadInfo, nullptr);
    EXPECT_EQ(detector._pHangProvider, nullptr);
    EXPECT_EQ(UiHangDetector::_instance.load(), nullptr);
  }

  static void ExpectSample(
      Sample& sample,
      UiHangSampleKind kind,
      std::chrono::milliseconds timestamp,
      std::chrono::milliseconds duration
  ) {
    EXPECT_EQ(sample.GetUiHangSampleKind(), kind);
    EXPECT_EQ(sample.GetTimestamp(), timestamp);
    auto values = sample.GetValues();
    ASSERT_EQ(values.size(), 1u);
    EXPECT_EQ(values[0], std::chrono::nanoseconds(duration).count());
    EXPECT_FALSE(sample.GetFrames().empty());
    EXPECT_EQ(sample.GetRumViewContext().view_id, "detected-view");
  }

  // declared before the runtime, which reports its thread ID as the window's thread
  HungThread _uiThread;
  size_t _previousValuesCount = 0;
  ThreadList _threadList;
  std::shared_ptr<ThreadInfo> _pThread;
  FakeRumView _rumView;
  FakeRuntime _runtime{_uiThread.Id()};
};

using namespace std::chrono_literals;

TEST_F(UiHangDetectorSessionTests, ProbeCarriesSessionId) {
  SessionProviders providers;
  auto detector = StartDetector(41, providers, 0ms);

  _runtime.Deliver(Probe(41));
  _runtime.RunTick();

  std::vector<MSG> posts = _runtime.Posts();
  ASSERT_EQ(posts.size(), 2u);
  for (const MSG& post : posts) {
    EXPECT_EQ(post.hwnd, kWindow);
    EXPECT_EQ(post.message, kProbeMessage);
    EXPECT_EQ(post.wParam, 41u);
  }
  detector->Stop();
}

TEST_F(UiHangDetectorSessionTests, AcknowledgementBeforePublicationSkipsHang) {
  SessionProviders providers;
  HangCallbacks callbacks;
  auto detector = StartDetector(41, providers, 0ms);
  ASSERT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));
  _pThread->SetLastWaitSampleTimestamp(50ms);
  _runtime.SetTime(200ms);
  // The watchdog saw the probe pending, but has not committed its detection.
  _runtime.onTimestamp = [&] { _runtime.Deliver(Probe(41)); };
  _runtime.RunTick();
  _runtime.RunTick();
  EXPECT_EQ(_runtime.Posts().size(), 2u);
  EXPECT_TRUE(providers.Drain().empty());
  EXPECT_TRUE(callbacks.events.empty());
  EXPECT_EQ(_runtime.captures, 0u);
  EXPECT_EQ(_pThread->GetCurrentHangId(), 0u);
  EXPECT_EQ(_pThread->SetLastWaitSampleTimestamp(0ns), 50ms);
  DetectHang(200ms);
  EXPECT_EQ(providers.Drain().size(), 1u);
  ASSERT_EQ(callbacks.events.size(), 1u);
  EXPECT_EQ(callbacks.events.front().second, WINDOWS_UI_HANG_STARTED);
}

TEST_F(UiHangDetectorSessionTests, DelayedPublicationAdvancesDetectionTimestamp) {
  SessionProviders providers;
  auto detector = StartDetector(41, providers, 0ms);
  _runtime.SetTime(200ms);
  // Simulate watchdog preemption between threshold check and publication under lock.
  _runtime.onTimestamp = [&] {
    EXPECT_EQ(_pThread->GetCurrentHangId(), 0u);
    _runtime.SetTime(225ms);
  };
  _runtime.RunTick();
  ASSERT_TRUE(_pThread->IsHangDetected());

  _runtime.SetTime(300ms);
  _runtime.Deliver(Probe(41));
  _runtime.RunTick();

  auto samples = providers.Drain();
  ASSERT_EQ(samples.size(), 2u);
  ExpectSample(samples[0], UiHangSampleKind::Detected, 225ms, 225ms);
  ExpectSample(samples[1], UiHangSampleKind::Recovered, 300ms, 75ms);

  // A backward wall-clock step before publication must not shrink initial duration.
  _runtime.SetTime(500ms);
  _runtime.onTimestamp = [&] { _runtime.SetTime(450ms); };
  _runtime.RunTick();
  samples = providers.Drain();
  ASSERT_EQ(samples.size(), 1u);
  ExpectSample(samples[0], UiHangSampleKind::Detected, 500ms, 200ms);
  detector->Stop();
}

TEST_F(
    UiHangDetectorSessionTests, NonAdvancingRecoveryClockKeepsOrderedPositiveEndpoint
) {
  SessionProviders providers;
  auto detector = StartDetector(41, providers, 0ms);

  // Same system_clock tick as detection (timestamp == _hangDetectionTimestamp).
  DetectHang(0ms);
  _runtime.Deliver(Probe(41));
  _runtime.RunTick();
  auto samples = providers.Drain();
  ASSERT_EQ(samples.size(), 2u);
  ExpectSample(samples[0], UiHangSampleKind::Detected, 200ms, 200ms);
  EXPECT_EQ(samples[1].GetUiHangSampleKind(), UiHangSampleKind::Recovered);
  EXPECT_EQ(samples[1].GetTimestamp(), 200ms + 1ns);
  EXPECT_EQ(samples[1].GetValues()[0], 1);

  // Backward wall-clock jump at recovery (timestamp < _hangDetectionTimestamp).
  DetectHang(200ms);
  _runtime.SetTime(350ms);
  _runtime.Deliver(Probe(41));
  EXPECT_EQ(_pThread->SetLastWaitSampleTimestamp(0ns), 350ms);
  _runtime.RunTick();
  samples = providers.Drain();
  ASSERT_EQ(samples.size(), 2u);
  ExpectSample(samples[0], UiHangSampleKind::Detected, 400ms, 200ms);
  EXPECT_EQ(samples[1].GetUiHangSampleKind(), UiHangSampleKind::Recovered);
  EXPECT_EQ(samples[1].GetTimestamp(), 400ms + 1ns);
  EXPECT_EQ(samples[1].GetValues()[0], 1);
  detector->Stop();
}

TEST_F(
    UiHangDetectorSessionTests, RecoveredStackKeepsOrderedStartFramesAndTruncationMarker
) {
  SessionProviders providers;
  auto detector = StartDetector(41, providers, 0ms);
  _runtime.truncateStack = true;
  DetectHang(0ms);
  _runtime.SetTime(300ms);
  _runtime.Deliver(Probe(41));
  _runtime.RunTick();
  auto samples = providers.Drain();
  ASSERT_EQ(samples.size(), 2u);
  EXPECT_EQ(_runtime.captures, 1u);
  const std::array<uint64_t, 3> expected{0x4321, 0x1234, 0};
  for (auto& sample : samples)
    EXPECT_TRUE(std::ranges::equal(sample.GetFrames(), expected));
}

TEST_F(UiHangDetectorSessionTests, AcknowledgementNeedsWindowMessageAndSession) {
  SessionProviders providers;
  auto detector = StartDetector(42, providers, 0ms);

  MSG otherWindow = Probe(42);
  otherWindow.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0xBAD));
  MSG otherMessage = Probe(42);
  ++otherMessage.message;
  for (const MSG& message : {otherWindow, otherMessage, Probe(41), Probe(43)}) {
    _runtime.Deliver(message);
    EXPECT_FALSE(IsProbeObserved(*detector));
  }

  _runtime.Deliver(Probe(42));
  EXPECT_TRUE(IsProbeObserved(*detector));
  detector->Stop();
}

TEST_F(UiHangDetectorSessionTests, QueuedProbeOfPreviousSessionIsIgnoredAfterRestart) {
  SessionProviders first;
  auto firstDetector = StartDetector(41, first, 0ms);
  // the probe of session 41 stays queued on the window while session 41 stops
  firstDetector->Stop();
  firstDetector.reset();
  _runtime.Deliver(Probe(41));

  SessionProviders second;
  auto secondDetector = StartDetector(42, second, 1000ms);
  _runtime.Deliver(Probe(41));
  EXPECT_FALSE(IsProbeObserved(*secondDetector));

  // the stale probe did not acknowledge session 42: its own probe hangs
  DetectHang(1000ms);
  _runtime.SetTime(1300ms);
  _runtime.Deliver(Probe(42));
  _runtime.RunTick();
  EXPECT_FALSE(_pThread->IsHangDetected());
  std::vector<Sample> samples = second.Drain();
  ASSERT_EQ(samples.size(), 2u);
  ExpectSample(samples[0], UiHangSampleKind::Detected, 1200ms, 200ms);
  ExpectSample(samples[1], UiHangSampleKind::Recovered, 1300ms, 100ms);
  EXPECT_TRUE(first.Drain().empty());

  secondDetector->Stop();
  EXPECT_TRUE(second.Drain().empty());
  ExpectSessionCleared(*secondDetector);
}

TEST_F(UiHangDetectorSessionTests, HangRecoveredBeforeStopEndsOnce) {
  SessionProviders providers;
  HangCallbacks callbacks;
  HangCallbacks rejected;
  auto detector = StartDetector(41, providers, 0ms);
  callbacks.onEvent = [&] { _rumView.Set("changed-by-callback"); };
  ASSERT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));
  EXPECT_FALSE(detector->RegisterCallback(HangCallbacks::Record, &rejected));
  EXPECT_FALSE(detector->RegisterCallback(nullptr, &rejected));
  DetectHang(0ms);
  const auto id = _pThread->GetCurrentHangId();
  _rumView.Set("changed-during-hang");

  // Recovery must still succeed when a fresh stack walk is unavailable.
  auto saved = StackFrameCollector::GetLoaderFlagsState();
  StackFrameCollector::SetLoaderFlagsState(
      StackFrameCollector::LoaderFlagsState::Mismatch
  );
  _runtime.SetTime(300ms);
  _runtime.Deliver(Probe(41));
  EXPECT_EQ(_pThread->GetCurrentHangId(), 0u);  // before the watchdog's next tick
  _runtime.RunTick();
  StackFrameCollector::SetLoaderFlagsState(saved);
  EXPECT_FALSE(_pThread->IsHangDetected());
  _runtime.SetTime(500ms);
  detector->Stop();

  std::vector<Sample> samples = providers.Drain();
  ASSERT_EQ(samples.size(), 2u);
  ExpectSample(samples[0], UiHangSampleKind::Detected, 200ms, 200ms);
  ExpectSample(samples[1], UiHangSampleKind::Recovered, 300ms, 100ms);
  EXPECT_EQ(samples[0].GetHangId(), id);
  EXPECT_EQ(samples[1].GetHangId(), id);
  EXPECT_GT(id, 0u);
  EXPECT_EQ(
      callbacks.events,
      (HangCallbacks::Events{
          {id, WINDOWS_UI_HANG_STARTED}, {id, WINDOWS_UI_HANG_ENDED}
      })
  );
  EXPECT_TRUE(rejected.events.empty());
  EXPECT_TRUE(std::ranges::equal(samples[0].GetFrames(), samples[1].GetFrames()));
  EXPECT_EQ(
      samples[0].GetRumViewContext().view_name, samples[1].GetRumViewContext().view_name
  );
  // Stop leaves the wait timestamp set by the recovery
  EXPECT_EQ(_pThread->SetLastWaitSampleTimestamp(0ns), 300ms);
  ExpectSessionCleared(*detector);
}

TEST_F(UiHangDetectorSessionTests, FailedSecondStartUsesFreshRecoveryContext) {
  SessionProviders providers;
  auto detector = StartDetector(41, providers, 0ms);
  DetectHang(0ms);
  auto firstId = _pThread->GetCurrentHangId();
  _runtime.SetTime(300ms);
  _runtime.Deliver(Probe(41));
  _runtime.RunTick();
  ASSERT_EQ(providers.Drain().size(), 2u);

  // An unsafe unwind at detection must not resurrect the hang start's context.
  auto saved = StackFrameCollector::GetLoaderFlagsState();
  StackFrameCollector::SetLoaderFlagsState(
      StackFrameCollector::LoaderFlagsState::Mismatch
  );
  DetectHang(300ms);
  StackFrameCollector::SetLoaderFlagsState(saved);
  auto id = _pThread->GetCurrentHangId();
  EXPECT_GT(id, firstId);
  EXPECT_TRUE(providers.Drain().empty());
  _rumView.Set("fresh-view");
  _runtime.SetTime(600ms);
  _runtime.Deliver(Probe(41));
  _runtime.RunTick();

  auto samples = providers.Drain();
  ASSERT_EQ(samples.size(), 1u);
  EXPECT_EQ(samples[0].GetUiHangSampleKind(), UiHangSampleKind::Recovered);
  EXPECT_EQ(samples[0].GetHangId(), id);
  EXPECT_EQ(samples[0].GetRumViewContext().view_id, "fresh-view");
  EXPECT_FALSE(samples[0].GetFrames().empty());
  EXPECT_EQ(samples[0].GetTimestamp(), 600ms);
  EXPECT_EQ(samples[0].GetValues()[0], std::chrono::nanoseconds(100ms).count());
  EXPECT_EQ(_pThread->GetCurrentHangId(), 0u);
}

TEST_F(UiHangDetectorSessionTests, CallbackDoesNotDependOnCapturingSamples) {
  SessionProviders providers;
  HangCallbacks callbacks;
  auto detector = StartDetector(41, providers, 0ms);
  ASSERT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));
  _runtime.failCapture = true;
  DetectHang(0ms);
  const auto id = _pThread->GetCurrentHangId();
  ASSERT_NE(id, 0u);
  EXPECT_EQ(callbacks.events, (HangCallbacks::Events{{id, WINDOWS_UI_HANG_STARTED}}));

  _runtime.SetTime(300ms);
  _runtime.Deliver(Probe(41));
  _runtime.RunTick();
  EXPECT_EQ(_runtime.captures, 2u);
  EXPECT_TRUE(providers.Drain().empty());
  EXPECT_EQ(
      callbacks.events,
      (HangCallbacks::Events{
          {id, WINDOWS_UI_HANG_STARTED}, {id, WINDOWS_UI_HANG_ENDED}
      })
  );
}

TEST_F(UiHangDetectorSessionTests, ProbeAcknowledgedDuringCaptureStillDeliversInOrder) {
  SessionProviders providers;
  HangCallbacks callbacks;
  PauseWatchdog capture;
  DWORD watchdogId = 0;
  auto detector = StartDetector(41, providers, 0ms);
  ASSERT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));
  _runtime.onCapture = [&] {
    watchdogId = ::GetCurrentThreadId();
    capture.Pause();
  };
  _runtime.SetTime(200ms);
  auto tick = std::async(std::launch::async, [&] { _runtime.RunTick(); });
  const bool paused = capture.entry.wait_for(kTimeout) == std::future_status::ready;
  EXPECT_TRUE(paused);
  const auto id = _pThread->GetCurrentHangId();
  EXPECT_NE(id, 0u);
  if (paused) {
    EXPECT_TRUE(callbacks.events.empty());
    _runtime.SetTime(300ms);
    _runtime.Deliver(Probe(41));
    EXPECT_FALSE(_pThread->IsHangDetected());
    EXPECT_TRUE(callbacks.events.empty());
  }
  capture.release.set_value();
  tick.get();
  _runtime.RunTick();
  EXPECT_EQ(
      callbacks.events,
      (HangCallbacks::Events{
          {id, WINDOWS_UI_HANG_STARTED}, {id, WINDOWS_UI_HANG_ENDED}
      })
  );
  EXPECT_EQ(callbacks.threads, (std::vector<DWORD>{watchdogId, watchdogId}));
  EXPECT_NE(watchdogId, _uiThread.Id());
  auto samples = providers.Drain();
  ASSERT_EQ(samples.size(), 2u);
  EXPECT_EQ(samples[0].GetHangId(), id);
  EXPECT_EQ(samples[1].GetHangId(), id);
}

TEST_F(
    UiHangDetectorSessionTests, DeliveryDrainsSamplerAndExcludesOnlyTheMonitoredThread
) {
  SessionProviders providers;
  HangCallbacks callbacks;
  PauseWatchdog delivery;
  auto detector = StartDetector(41, providers, 0ms);
  _runtime.truncateStack = true;  // The fake raw hang capture doesn't suspend.
  callbacks.onEvent = [&] { delivery.Pause(); };
  ASSERT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));

  std::optional<ThreadInfo::StackCaptureScope> admitted(std::in_place, *_pThread);
  ASSERT_TRUE(static_cast<bool>(*admitted));
  const auto handle = _pThread->GetOsThreadHandle();
  const DWORD previousSuspendCount = ::SuspendThread(handle);
  ASSERT_NE(previousSuspendCount, static_cast<DWORD>(-1));
  EXPECT_EQ(previousSuspendCount, 0u);
  _runtime.SetTime(200ms);
  auto tick = std::async(std::launch::async, [&] { _runtime.RunTick(); });
  EXPECT_TRUE(WaitForSamplerExclusion(*_pThread));
  EXPECT_EQ(delivery.entry.wait_for(0ms), std::future_status::timeout);

  EXPECT_EQ(::ResumeThread(handle), previousSuspendCount + 1);
  admitted.reset();
  EXPECT_EQ(delivery.entry.wait_for(kTimeout), std::future_status::ready);
  {
    ThreadInfo other(::GetCurrentThreadId(), nullptr);
    ThreadInfo::StackCaptureScope blocked(*_pThread);
    ThreadInfo::StackCaptureScope unaffected(other);
    EXPECT_FALSE(static_cast<bool>(blocked));
    EXPECT_TRUE(static_cast<bool>(unaffected));
  }
  delivery.release.set_value();
  tick.get();
  ThreadInfo::StackCaptureScope afterDelivery(*_pThread);
  EXPECT_TRUE(static_cast<bool>(afterDelivery));
}

TEST_F(UiHangDetectorSessionTests, CallbackRunsBeforeContendedRumLookupCompletes) {
  SessionProviders providers;
  HangCallbacks callbacks;
  std::promise<void> delivered;
  auto ready = delivered.get_future();
  auto detector = StartDetector(41, providers, 0ms);
  callbacks.onEvent = [&] { delivered.set_value(); };
  ASSERT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));
  auto viewLock = _rumView.LockView();
  _runtime.SetTime(200ms);
  auto tick = std::async(std::launch::async, [&] { _runtime.RunTick(); });

  // The lock stays held through notification. The sample can only be enriched
  // and published after release.
  EXPECT_EQ(ready.wait_for(kTimeout), std::future_status::ready);
  EXPECT_TRUE(providers.Drain().empty());
  viewLock.unlock();
  tick.get();
  auto samples = providers.Drain();
  ASSERT_EQ(samples.size(), 1u);
  ExpectSample(samples.front(), UiHangSampleKind::Detected, 200ms, 200ms);
  EXPECT_EQ(
      callbacks.events,
      (HangCallbacks::Events{{samples.front().GetHangId(), WINDOWS_UI_HANG_STARTED}})
  );
}

TEST_F(UiHangDetectorSessionTests, LateInstallAndReinstallCannotInheritStarted) {
  for (const bool reinstall : {false, true}) {
    SCOPED_TRACE(reinstall);
    SessionProviders providers;
    HangCallbacks callbacks;
    PauseWatchdog capture;
    auto detector = StartDetector(41, providers, 0ms);
    if (reinstall) {
      ASSERT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));
    }

    _runtime.onCapture = [&] { capture.Pause(); };
    _runtime.SetTime(200ms);
    auto tick = std::async(std::launch::async, [&] { _runtime.RunTick(); });
    EXPECT_EQ(capture.entry.wait_for(kTimeout), std::future_status::ready);
    EXPECT_NE(_pThread->GetCurrentHangId(), 0u);  // detection has committed
    if (reinstall) {
      EXPECT_TRUE(detector->RegisterCallback(nullptr, nullptr));
    }
    EXPECT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));
    capture.release.set_value();
    tick.get();
    _runtime.SetTime(300ms);
    _runtime.Deliver(Probe(41));
    _runtime.RunTick();

    EXPECT_TRUE(callbacks.events.empty());
    EXPECT_EQ(providers.Drain().size(), 2u);
  }
}

TEST_F(UiHangDetectorSessionTests, ReinstallCannotInheritEndedFromSameCallback) {
  SessionProviders providers;
  HangCallbacks callbacks;
  auto detector = StartDetector(41, providers, 0ms);
  ASSERT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));
  DetectHang(0ms);
  const auto oldId = _pThread->GetCurrentHangId();
  ASSERT_TRUE(detector->RegisterCallback(nullptr, nullptr));
  ASSERT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));
  _runtime.SetTime(300ms);
  _runtime.Deliver(Probe(41));
  _runtime.RunTick();
  EXPECT_EQ(
      callbacks.events, (HangCallbacks::Events{{oldId, WINDOWS_UI_HANG_STARTED}})
  );

  DetectHang(300ms);
  const auto nextId = _pThread->GetCurrentHangId();
  _runtime.SetTime(600ms);
  _runtime.Deliver(Probe(41));
  _runtime.RunTick();
  EXPECT_NE(nextId, oldId);
  EXPECT_EQ(
      callbacks.events,
      (HangCallbacks::Events{
          {oldId, WINDOWS_UI_HANG_STARTED},
          {nextId, WINDOWS_UI_HANG_STARTED},
          {nextId, WINDOWS_UI_HANG_ENDED}
      })
  );
}

TEST_F(UiHangDetectorSessionTests, UnregisterDrainsThrowingCallbackAndKeepsSampling) {
  struct CallbackFailure : std::runtime_error {
    explicit CallbackFailure(bool& destroyedInCallback)
        : std::runtime_error("hang callback failed"),
          destroyedInCallback(destroyedInCallback) {}
    ~CallbackFailure() override { destroyedInCallback = SdkCallbackScope::IsActive(); }

    bool& destroyedInCallback;
  };
  SessionProviders providers;
  HangCallbacks callbacks;
  PauseWatchdog delivery;
  bool destroyedInCallback = false;
  auto detector = StartDetector(41, providers, 0ms);
  callbacks.onEvent = [&] {
    delivery.Pause();
    throw CallbackFailure(destroyedInCallback);
  };
  ASSERT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));

  _runtime.SetTime(200ms);
  auto tick = std::async(std::launch::async, [&] { _runtime.RunTick(); });
  EXPECT_EQ(delivery.entry.wait_for(kTimeout), std::future_status::ready);
  const auto firstId = _pThread->GetCurrentHangId();
  auto unregister = std::async(std::launch::async, [&] {
    return detector->RegisterCallback(nullptr, nullptr);
  });
  EXPECT_TRUE(WaitForCallbackSlotToClear(*detector));
  EXPECT_EQ(unregister.wait_for(50ms), std::future_status::timeout);

  // The hook can acknowledge while the callback is blocked and unregister is
  // waiting. The watchdog can only observe the recovery after delivery returns.
  _runtime.SetTime(300ms);
  _runtime.Deliver(Probe(41));
  EXPECT_TRUE(IsProbeObserved(*detector));
  delivery.release.set_value();
  tick.get();
  EXPECT_TRUE(unregister.get());
  EXPECT_TRUE(destroyedInCallback);
  _runtime.RunTick();

  DetectHang(300ms);
  const auto secondId = _pThread->GetCurrentHangId();
  _runtime.SetTime(600ms);
  _runtime.Deliver(Probe(41));
  _runtime.RunTick();
  EXPECT_EQ(
      callbacks.events, (HangCallbacks::Events{{firstId, WINDOWS_UI_HANG_STARTED}})
  );
  auto samples = providers.Drain();
  ASSERT_EQ(samples.size(), 4u);
  EXPECT_EQ(samples[2].GetHangId(), secondId);
  EXPECT_EQ(samples[3].GetHangId(), secondId);
  EXPECT_EQ(samples[2].GetUiHangSampleKind(), UiHangSampleKind::Detected);
  EXPECT_EQ(samples[3].GetUiHangSampleKind(), UiHangSampleKind::Recovered);
}

TEST_F(UiHangDetectorSessionTests, ThrowingCallbackIsNotRetried) {
  SessionProviders providers;
  HangCallbacks callbacks;
  auto detector = StartDetector(41, providers, 0ms);
  callbacks.onEvent = [] { throw 42; };
  ASSERT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));
  DetectHang(0ms);
  const auto id = _pThread->GetCurrentHangId();
  _runtime.SetTime(300ms);
  _runtime.Deliver(Probe(41));
  _runtime.RunTick();
  _runtime.RunTick();
  EXPECT_EQ(
      callbacks.events,
      (HangCallbacks::Events{
          {id, WINDOWS_UI_HANG_STARTED}, {id, WINDOWS_UI_HANG_ENDED}
      })
  );
  EXPECT_TRUE(detector->RegisterCallback(nullptr, nullptr));
}

TEST_F(UiHangDetectorSessionTests, StopJoinsAnAdmittedCallback) {
  SessionProviders providers;
  HangCallbacks callbacks;
  PauseWatchdog delivery;
  auto detector = StartDetector(41, providers, 0ms);
  callbacks.onEvent = [&] { delivery.Pause(); };
  ASSERT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));
  _runtime.SetTime(200ms);
  _runtime.RunTick(false);
  EXPECT_EQ(delivery.entry.wait_for(kTimeout), std::future_status::ready);
  const auto id = _pThread->GetCurrentHangId();

  auto stop = std::async(std::launch::async, [&] { detector->Stop(); });
  EXPECT_TRUE(_runtime.WaitForStopSignal());
  EXPECT_EQ(stop.wait_for(50ms), std::future_status::timeout);
  delivery.release.set_value();
  stop.get();

  EXPECT_EQ(callbacks.events, (HangCallbacks::Events{{id, WINDOWS_UI_HANG_STARTED}}));
  ExpectSessionCleared(*detector);
}

TEST_F(UiHangDetectorSessionTests, ClosingAdmissionSuppressesDeliveryBeforeJoin) {
  SessionProviders providers;
  HangCallbacks callbacks;
  PauseWatchdog capture;
  auto detector = StartDetector(41, providers, 0ms);
  ASSERT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));
  _runtime.onCapture = [&] { capture.Pause(); };
  _runtime.SetTime(200ms);
  auto tick = std::async(std::launch::async, [&] { _runtime.RunTick(); });
  EXPECT_EQ(capture.entry.wait_for(kTimeout), std::future_status::ready);
  detector->CloseCallbackAdmission();
  capture.release.set_value();
  tick.get();
  _runtime.SetTime(300ms);
  _runtime.Deliver(Probe(41));
  _runtime.RunTick();
  EXPECT_TRUE(callbacks.events.empty());
  EXPECT_FALSE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));
  EXPECT_EQ(providers.Drain().size(), 2u);
}

TEST_F(UiHangDetectorSessionTests, HangActiveAtStopClearsMarkerWithoutEndSample) {
  SessionProviders providers;
  HangCallbacks callbacks;
  auto detector = StartDetector(41, providers, 0ms);
  ASSERT_TRUE(detector->RegisterCallback(HangCallbacks::Record, &callbacks));
  DetectHang(0ms);
  const auto id = _pThread->GetCurrentHangId();

  // an acknowledgement processed while Stop removes the hook still reaches the
  // detector, but the watchdog is gone and does not end the hang
  bool isLateProbeObserved = false;
  _runtime.OnRemoveHook([&] {
    _runtime.Deliver(Probe(41));
    isLateProbeObserved = IsProbeObserved(*detector);
  });
  _runtime.SetTime(500ms);
  detector->Stop();
  EXPECT_TRUE(isLateProbeObserved);
  EXPECT_EQ(callbacks.events, (HangCallbacks::Events{{id, WINDOWS_UI_HANG_STARTED}}));

  std::vector<Sample> samples = providers.Drain();
  ASSERT_EQ(samples.size(), 1u);
  ExpectSample(samples[0], UiHangSampleKind::Detected, 200ms, 200ms);
  // the next wait sample does not count the hang duration
  EXPECT_EQ(_pThread->SetLastWaitSampleTimestamp(0ns), 500ms);
  ExpectSessionCleared(*detector);

  detector->Stop();
  EXPECT_TRUE(providers.Drain().empty());
  EXPECT_EQ(_pThread->SetLastWaitSampleTimestamp(0ns), 0ns);
}

TEST_F(UiHangDetectorSessionTests, RepeatedSessionsOnSameWindowStayIndependent) {
  std::vector<std::unique_ptr<SessionProviders>> sessions;
  uint64_t previousId = 0;
  for (uint64_t sessionId = 1; sessionId <= 3; ++sessionId) {
    auto base = std::chrono::milliseconds(1000 * sessionId);
    sessions.push_back(std::make_unique<SessionProviders>());
    SessionProviders& providers = *sessions.back();
    auto detector = StartDetector(sessionId, providers, base);

    // probes of the stopped sessions reach the hook but acknowledge nothing
    for (uint64_t previous = 1; previous < sessionId; ++previous) {
      _runtime.Deliver(Probe(previous));
    }
    EXPECT_FALSE(IsProbeObserved(*detector));
    DetectHang(base);
    const auto id = _pThread->GetCurrentHangId();
    EXPECT_GT(id, previousId);
    previousId = id;
    _runtime.SetTime(base + 500ms);
    detector->Stop();
    ExpectSessionCleared(*detector);
    detector.reset();
    _runtime.Deliver(Probe(sessionId));

    std::vector<Sample> samples = providers.Drain();
    ASSERT_EQ(samples.size(), 1u);
    ExpectSample(samples[0], UiHangSampleKind::Detected, base + 200ms, 200ms);
    EXPECT_EQ(samples[0].GetHangId(), id);
    for (auto& session : sessions) {
      EXPECT_TRUE(session->Drain().empty());
    }
  }
}
