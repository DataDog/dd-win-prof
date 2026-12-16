// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include <gtest/gtest.h>

#include <condition_variable>
#include <functional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ScopedHandle.h"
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
      : _release(::CreateEventW(nullptr, TRUE, FALSE, nullptr)),
        _thread([this] { ::WaitForSingleObject(_release, INFINITE); }) {}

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
  ScopedHandle _release;
  std::thread _thread;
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
    void RunTick() {
      std::unique_lock<std::mutex> lock(_mutex);
      if (!WaitLocked(lock, "watchdog wait", [&] { return _waiting > 0; })) {
        return;
      }
      size_t waitCount = _waitCount;
      ++_ticks;
      _changed.notify_all();
      WaitLocked(lock, "watchdog tick", [&] {
        return _waitCount > waitCount && _waiting > 0;
      });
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
    bool truncateStack = false;
    size_t captures = 0;
    bool CaptureThreadStack(
        const std::shared_ptr<ThreadInfo>& thread,
        uint64_t* frames,
        uint16_t& count,
        bool& truncated
    ) override {
      ++captures;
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
    return std::unique_ptr<UiHangDetector>(
        new UiHangDetector(sessionId, kProbeMessage, &providers.hangs, _runtime)
    );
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

  // the hang marker is cleared and the session's references are released
  void ExpectSessionCleared(const UiHangDetector& detector) {
    EXPECT_FALSE(_pThread->IsHangDetected());
    EXPECT_EQ(_pThread->GetCurrentHangId(), 0u);
    EXPECT_EQ(detector._hangFrameCount, 0u);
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
  }

  // declared before the runtime, which reports its thread ID as the window's thread
  HungThread _uiThread;
  size_t _previousValuesCount = 0;
  ThreadList _threadList;
  std::shared_ptr<ThreadInfo> _pThread;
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
  auto detector = StartDetector(41, providers, 0ms);
  _pThread->SetLastWaitSampleTimestamp(50ms);
  _runtime.SetTime(200ms);
  // The watchdog saw the probe pending, but has not committed its detection.
  _runtime.onTimestamp = [&] { _runtime.Deliver(Probe(41)); };
  _runtime.RunTick();
  _runtime.RunTick();
  EXPECT_EQ(_runtime.Posts().size(), 2u);
  EXPECT_TRUE(providers.Drain().empty());
  EXPECT_EQ(_runtime.captures, 0u);
  EXPECT_EQ(_pThread->GetCurrentHangId(), 0u);
  EXPECT_EQ(_pThread->SetLastWaitSampleTimestamp(0ns), 50ms);
  DetectHang(200ms);
  EXPECT_EQ(providers.Drain().size(), 1u);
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
  _pThread->SetLastWaitSampleTimestamp(123ms);
  DetectHang(200ms);
  _runtime.SetTime(350ms);
  _runtime.Deliver(Probe(41));
  EXPECT_EQ(_pThread->GetLastWaitSampleTimestamp(), 123ms);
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
  auto detector = StartDetector(41, providers, 0ms);
  _pThread->SetLastWaitSampleTimestamp(50ms);
  DetectHang(0ms);
  const auto id = _pThread->GetCurrentHangId();

  // Recovery must still succeed when a fresh stack walk is unavailable.
  auto saved = StackFrameCollector::GetLoaderFlagsState();
  StackFrameCollector::SetLoaderFlagsState(
      StackFrameCollector::LoaderFlagsState::Mismatch
  );
  _runtime.SetTime(300ms);
  _runtime.Deliver(Probe(41));
  EXPECT_EQ(_pThread->GetCurrentHangId(), 0u);  // before the watchdog's next tick
  EXPECT_EQ(_pThread->GetLastWaitSampleTimestamp(), 50ms);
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
  EXPECT_TRUE(std::ranges::equal(samples[0].GetFrames(), samples[1].GetFrames()));
  // Neither recovery nor Stop rewrites the wait timestamp.
  EXPECT_EQ(_pThread->GetLastWaitSampleTimestamp(), 50ms);
  ExpectSessionCleared(*detector);
}

TEST_F(UiHangDetectorSessionTests, FailedSecondStartRetriesStackCaptureOnRecovery) {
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
  _runtime.SetTime(600ms);
  _runtime.Deliver(Probe(41));
  _runtime.RunTick();

  auto samples = providers.Drain();
  ASSERT_EQ(samples.size(), 1u);
  EXPECT_EQ(samples[0].GetUiHangSampleKind(), UiHangSampleKind::Recovered);
  EXPECT_EQ(samples[0].GetHangId(), id);
  EXPECT_FALSE(samples[0].GetFrames().empty());
  EXPECT_EQ(samples[0].GetTimestamp(), 600ms);
  EXPECT_EQ(samples[0].GetValues()[0], std::chrono::nanoseconds(100ms).count());
  EXPECT_EQ(_pThread->GetCurrentHangId(), 0u);
}

TEST_F(UiHangDetectorSessionTests, HangActiveAtStopClearsMarkerWithoutEndSample) {
  SessionProviders providers;
  auto detector = StartDetector(41, providers, 0ms);
  _pThread->SetLastWaitSampleTimestamp(50ms);
  DetectHang(0ms);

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

  std::vector<Sample> samples = providers.Drain();
  ASSERT_EQ(samples.size(), 1u);
  ExpectSample(samples[0], UiHangSampleKind::Detected, 200ms, 200ms);
  // Active stop clears the hang ID without rewriting the wait timestamp.
  EXPECT_EQ(_pThread->GetLastWaitSampleTimestamp(), 50ms);
  ExpectSessionCleared(*detector);

  detector->Stop();
  EXPECT_TRUE(providers.Drain().empty());
  EXPECT_EQ(_pThread->GetLastWaitSampleTimestamp(), 50ms);
}

TEST_F(UiHangDetectorSessionTests, StartAndRecoveryAffectOnlyMonitoredThreadLiveId) {
  HungThread otherThread;
  _threadList.AddThread(otherThread.Id(), otherThread.DuplicateHandle());
  auto pOther = _threadList.GetThread(otherThread.Id());
  ASSERT_NE(pOther, nullptr);
  pOther->SetCurrentHangId(99);
  pOther->SetLastWaitSampleTimestamp(77ms);
  _pThread->SetLastWaitSampleTimestamp(55ms);

  SessionProviders providers;
  auto detector = StartDetector(41, providers, 0ms);
  DetectHang(0ms);
  EXPECT_NE(_pThread->GetCurrentHangId(), 0u);
  EXPECT_EQ(pOther->GetCurrentHangId(), 99u);
  EXPECT_EQ(_pThread->GetLastWaitSampleTimestamp(), 55ms);
  EXPECT_EQ(pOther->GetLastWaitSampleTimestamp(), 77ms);

  _runtime.SetTime(300ms);
  _runtime.Deliver(Probe(41));
  EXPECT_EQ(_pThread->GetCurrentHangId(), 0u);
  EXPECT_EQ(pOther->GetCurrentHangId(), 99u);
  EXPECT_EQ(_pThread->GetLastWaitSampleTimestamp(), 55ms);
  EXPECT_EQ(pOther->GetLastWaitSampleTimestamp(), 77ms);
  _runtime.RunTick();

  DetectHang(300ms);
  detector->Stop();
  EXPECT_EQ(_pThread->GetCurrentHangId(), 0u);
  EXPECT_EQ(pOther->GetCurrentHangId(), 99u);
  EXPECT_EQ(_pThread->GetLastWaitSampleTimestamp(), 55ms);
  EXPECT_EQ(pOther->GetLastWaitSampleTimestamp(), 77ms);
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
