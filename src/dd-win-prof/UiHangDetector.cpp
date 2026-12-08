// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include "UiHangDetector.h"

#include <algorithm>

#include "Log.h"
#include "OpSysTools.h"
#include "ProfilingConstants.h"
#include "SdkCallbackScope.h"
#include "pch.h"

std::atomic<UiHangDetector*> UiHangDetector::_instance = nullptr;
std::mutex UiHangDetector::_instanceMutex;

constexpr const wchar_t* ThreadName = L"DD_UI_Hang";

namespace {
template <typename... Args>
void WarnNoexcept(const Args&... args) noexcept {
  try {
    Log::Warn(args...);
  } catch (...) {
  }
}

class Win32UiHangDetectorRuntime final : public IUiHangDetectorRuntime {
 public:
  HANDLE CreateStopEvent() override {
    return ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
  }

  BOOL SetEvent(HANDLE hEvent) override { return ::SetEvent(hEvent); }

  DWORD WaitForSingleObject(HANDLE hHandle, DWORD milliseconds) override {
    return ::WaitForSingleObject(hHandle, milliseconds);
  }

  BOOL CloseHandle(HANDLE hHandle) override { return ::CloseHandle(hHandle); }

  BOOL IsWindow(HWND hWnd) override { return ::IsWindow(hWnd); }

  DWORD GetWindowThreadProcessId(HWND hWnd, DWORD* pProcessId) override {
    return ::GetWindowThreadProcessId(hWnd, pProcessId);
  }

  bool InstallMessageHook(DWORD threadId, MessageCallback onMessage) override {
    _onMessage.store(onMessage, std::memory_order_release);
    // Thread-specific hook on the window's UI thread. A global hook
    // (dwThreadId == 0) would inject this DLL into every GUI process on the
    // desktop, locking the file so rebuilds of consumers (e.g. UIApp) fail.
    // hMod is NULL because the hook procedure lives in this process.
    _hHook = ::SetWindowsHookExW(WH_GETMESSAGE, GetMsgProc, nullptr, threadId);
    return _hHook != nullptr;
  }

  bool RemoveMessageHook() override {
    HHOOK hHook = std::exchange(_hHook, nullptr);
    return (hHook == nullptr) || (::UnhookWindowsHookEx(hHook) != FALSE);
  }

  BOOL PostMessageW(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam) override {
    return ::PostMessageW(hWnd, message, wParam, lParam);
  }

  std::unique_ptr<std::thread> StartThread(std::function<void()> threadProc) override {
    return std::make_unique<std::thread>(std::move(threadProc));
  }

  std::chrono::nanoseconds GetHighPrecisionTimestamp() override {
    return OpSysTools::GetHighPrecisionTimestamp();
  }

 private:
  static LRESULT CALLBACK GetMsgProc(int code, WPARAM wParam, LPARAM lParam) {
    if ((code == HC_ACTION) && (wParam == PM_REMOVE) && (lParam != 0)) {
      _onMessage.load(std::memory_order_acquire)(*reinterpret_cast<const MSG*>(lParam));
    }
    // onMessage has returned, so no lock is held if the rest of the chain reenters
    return ::CallNextHookEx(nullptr, code, wParam, lParam);
  }

  // static because a hook procedure receives no context
  inline static std::atomic<MessageCallback> _onMessage{nullptr};
  HHOOK _hHook = nullptr;
};
constinit Win32UiHangDetectorRuntime g_win32Runtime;
}  // namespace

UiHangDetector::UiHangDetector(
    uint64_t sessionId,
    UINT hangProbeMessageId,
    UiHangProvider* pHangProvider,
    IRumViewContextProvider* pRumViewContextProvider
)
    : UiHangDetector(
          sessionId,
          hangProbeMessageId,
          pHangProvider,
          pRumViewContextProvider,
          g_win32Runtime
      ) {}

UiHangDetector::UiHangDetector(
    uint64_t sessionId,
    UINT hangProbeMessageId,
    UiHangProvider* pHangProvider,
    IRumViewContextProvider* pRumViewContextProvider,
    IUiHangDetectorRuntime& runtime
)
    : _runtime(runtime),
      _sessionId(sessionId),
      _hangProbeMessageId(hangProbeMessageId),
      _hWnd(nullptr),
      _pHangProvider(pHangProvider),
      _pRumViewContextProvider(pRumViewContextProvider),
      _isHookInstalled(false),
      _stopEvent(nullptr),
      _pWatchdogThread(nullptr),
      _stopRequested(false),
      _isStopped(false),
      _isProcessed(false),
      _state(WatchdogState::None),
      _processedProbeTimestamp(0ns),
      _postProbeTimestamp(0ns),
      _lastNoHangTimestamp(0ns),
      _hangDetectionTimestamp(0ns),
      _initialHangDuration(0ns) {}

UiHangDetector::~UiHangDetector() noexcept { Stop(); }

void UiHangDetector::OnMessage(const MSG& message) {
  std::lock_guard<std::mutex> lock(_instanceMutex);
  UiHangDetector* pDetector = _instance.load(std::memory_order_acquire);
  if (pDetector != nullptr) {
    pDetector->ProcessMessage(message);
  }
}

bool UiHangDetector::MonitorWindowHangs(HWND hWnd, ThreadList* pThreadList) noexcept
    try {
  if (_isStopped) {
    Log::Warn("UI hang detector has already been stopped.");
    return false;
  }

  if (hWnd == nullptr) {
    return false;
  }

  // we can't monitor more than one window at a time
  if (_instance.load(std::memory_order_acquire) != nullptr) {
    Log::Warn("Impossible to monitor more than one window for UI hang detection.");
    return false;
  }

  if (_pHangProvider == nullptr) {
    Log::Debug("Null UiHangProvider passed to UiHangDetector.");
    return false;
  }

  if (_pRumViewContextProvider == nullptr) {
    Log::Debug("Null IRumViewContextProvider passed to UiHangDetector.");
    return false;
  }

  if (pThreadList == nullptr) {
    Log::Debug("Null ThreadList passed to UiHangDetector.");
    return false;
  }

  if (!Activate(hWnd, pThreadList)) {
    // release what the successful stages acquired so that a later call can succeed
    Deactivate();
    return false;
  }

  return true;
} catch (const std::exception& error) {
  WarnNoexcept("Failed to activate UI hang detection: ", error.what());
  Deactivate();
  return false;
} catch (...) {
  WarnNoexcept("Failed to activate UI hang detection: non-standard exception.");
  Deactivate();
  return false;
}

// Returns false at the first stage that fails; _instance is set last, once everything
// the hook notifications and the watchdog rely on exists.
bool UiHangDetector::Activate(HWND hWnd, ThreadList* pThreadList) {
  // manual reset event set to stop the watchdog thread
  _stopEvent = _runtime.CreateStopEvent();
  if (_stopEvent == nullptr) {
    Log::Warn("Failed to create the stop event.");
    return false;
  }

  if (_runtime.IsWindow(hWnd) == FALSE) {
    Log::Warn("The window handle to monitor is invalid.");
    return false;
  }

  DWORD pid = 0;
  DWORD tid = _runtime.GetWindowThreadProcessId(hWnd, &pid);
  if (tid == 0) {
    return false;
  }
  if (pid != ::GetCurrentProcessId()) {
    Log::Warn("The window to monitor does not belong to the current process.");
    return false;
  }

  // get the ThreadInfo corresponding to the hWnd's thread
  _pThreadInfo = pThreadList->GetThread(tid);
  if (_pThreadInfo == nullptr) {
    Log::Warn("The window to monitor does not belong to a monitored thread.");
    return false;
  }
  _hWnd = hWnd;

  if (!_runtime.InstallMessageHook(tid, OnMessage)) {
    DWORD lastError = ::GetLastError();
    Log::Warn(
        "Failed to set Windows hook for UI hang detection. Error code: ", lastError
    );
    return false;
  }
  _isHookInstalled = true;

  // create the watchdog thread
  try {
    auto pWatchdogThread = _runtime.StartThread([this] {
      OpSysTools::SetNativeThreadName(ThreadName);
      WatchdogLoop();
    });
    if (pWatchdogThread == nullptr || !pWatchdogThread->joinable()) {
      Log::Warn("Failed to create a joinable UI hang watchdog thread.");
      return false;
    }
    _pWatchdogThread = std::move(pWatchdogThread);
  } catch (const std::exception& error) {
    Log::Warn("Failed to create the UI hang watchdog thread: ", error.what());
    return false;
  }

  _instance.store(this, std::memory_order_release);
  return true;
}

// Releases whatever Activate() acquired; each step is skipped when already done.
void UiHangDetector::Deactivate() noexcept {
  // Stop the watchdog first: hook notifications keep reaching this detector until it
  // has exited, so it can't mistake the teardown for a hang.
  if (_pWatchdogThread != nullptr) {
    _stopRequested.store(true, std::memory_order_release);
    try {
      if (_runtime.SetEvent(_stopEvent) == FALSE) {
        WarnNoexcept(
            "Failed to signal the UI hang watchdog. Error code: ", ::GetLastError()
        );
      }
    } catch (...) {
      WarnNoexcept("Failed to signal the UI hang watchdog.");
    }

    try {
      if (_pWatchdogThread->joinable()) {
        if (_pWatchdogThread->get_id() == std::this_thread::get_id()) {
          WarnNoexcept("UI hang watchdog cannot stop itself.");
          std::terminate();
        }
        _pWatchdogThread->join();
      }
    } catch (const std::exception& error) {
      WarnNoexcept("Failed to join the UI hang watchdog: ", error.what());
      std::terminate();
    } catch (...) {
      WarnNoexcept("Failed to join the UI hang watchdog.");
      std::terminate();
    }
    _pWatchdogThread.reset();
  }

  if (_isHookInstalled) {
    try {
      if (!_runtime.RemoveMessageHook()) {
        WarnNoexcept(
            "Failed to remove the UI hang hook. Error code: ", ::GetLastError()
        );
      }
    } catch (...) {
      WarnNoexcept("Failed to remove the UI hang hook.");
    }
    _isHookInstalled = false;
  }

  // Taken last, so the mutex is never held while joining or unhooking. It waits for a
  // hook notification being processed; later ones, which can arrive even after the
  // hook was removed, find no detector.
  try {
    std::lock_guard<std::mutex> lock(_instanceMutex);
    if (_instance.load(std::memory_order_relaxed) == this) {
      _instance.store(nullptr, std::memory_order_release);
    }
  } catch (...) {
    WarnNoexcept("Failed to clear the active UI hang detector.");
  }

  // The watchdog is gone, so a hang still active stays without an end sample. Its
  // marker must not keep suppressing wait samples, and the next wait sample must not
  // count the hang duration.
  if (_state == WatchdogState::Hang) {
    _state = WatchdogState::None;
    try {
      _pThreadInfo->SetLastWaitSampleTimestamp(_runtime.GetHighPrecisionTimestamp());
    } catch (...) {
      WarnNoexcept("Failed to reset the wait timestamp of the UI thread.");
    }
    ClearHang();
  }

  if (_stopEvent != nullptr) {
    try {
      if (_runtime.CloseHandle(_stopEvent) == FALSE) {
        WarnNoexcept(
            "Failed to close the UI hang stop event. Error code: ", ::GetLastError()
        );
      }
    } catch (...) {
      WarnNoexcept("Failed to close the UI hang stop event.");
    }
    _stopEvent = nullptr;
  }

  _hWnd = nullptr;
  _pThreadInfo.reset();
}

bool UiHangDetector::RegisterCallback(WindowsUIHangCallback callback, void* userData) {
  std::unique_lock lock(_callbackMutex);
  if (_callbackAdmissionClosed) {
    return false;
  }
  if (callback == nullptr) {
    if (userData != nullptr) {
      return false;
    }
    _callback = nullptr;
    _callbackUserData = nullptr;
    _callbackDrained.wait(lock, [this] { return !_callbackInFlight; });
    return true;
  }
  if (_callback != nullptr) {
    return false;
  }
  ++_callbackGeneration;
  _callback = callback;
  _callbackUserData = userData;
  return true;
}

void UiHangDetector::CloseCallbackAdmission() noexcept {
  std::lock_guard lock(_callbackMutex);
  _callbackAdmissionClosed = true;
  _callback = nullptr;
  _callbackUserData = nullptr;
}

bool UiHangDetector::DispatchCallback(uint64_t generation, uint32_t event) noexcept {
  if (generation == 0) {
    return false;
  }

  WindowsUIHangCallback callback;
  void* userData;
  {
    std::lock_guard lock(_callbackMutex);
    if (_callback == nullptr || _callbackGeneration != generation) {
      return false;
    }
    _callbackInFlight = true;
    callback = _callback;
    userData = _callbackUserData;
  }

  struct Completion {
    UiHangDetector& detector;
    ~Completion() {
      std::lock_guard lock(detector._callbackMutex);
      detector._callbackInFlight = false;
      detector._callbackDrained.notify_all();
    }
  } completion{*this};

  // The watchdog's own capture has resumed the UI already. Also drain any
  // ordinary capture of this thread and keep new ones out through delivery.
  ThreadInfo::HangCallbackScope captureExclusion(*_pThreadInfo);
  // Keep the guard active while handling and destroying SDK exceptions as well.
  SdkCallbackScope callbackScope;
  try {
    callback(_currentHangId, event, userData);
  } catch (const std::exception& error) {
    WarnNoexcept("UI hang callback threw: ", error.what());
  } catch (...) {
    WarnNoexcept("UI hang callback threw.");
  }
  // An admitted call counts as dispatched even if it threw. The event is not retried.
  return true;
}

void UiHangDetector::Stop() noexcept {
  CloseCallbackAdmission();
  _isStopped = true;
  Deactivate();

  // the providers belong to the profiling session that is ending
  _pHangProvider = nullptr;
  _pRumViewContextProvider = nullptr;
}

void UiHangDetector::ClearHang() {
  _pThreadInfo->SetCurrentHangId(0);
  _currentHangId = 0;
  _hangFrameCount = 0;
  _hangView = {};
}

bool IUiHangDetectorRuntime::CaptureThreadStack(
    const std::shared_ptr<ThreadInfo>& thread,
    uint64_t* frames,
    uint16_t& framesCount,
    bool& isTruncated
) {
  StackFrameCollector::CheckLoaderFlags();
  StackFrameCollector collector;
  CONTEXT seedContext;
  const auto handle = thread->GetOsThreadHandle();
  if (!collector.TrySuspendThread(thread, seedContext)) {
    return false;
  }
  struct ResumeOnExit {
    HANDLE handle;
    ~ResumeOnExit() { ::ResumeThread(handle); }
  } resume{handle};
  return collector.CaptureStack(handle, seedContext, frames, framesCount, isTruncated);
}

bool UiHangDetector::CaptureHangStack() noexcept try {
  bool isTruncated = false;
  uint16_t framesCount = MaxFrameCount;
  if (!_runtime.CaptureThreadStack(
          _pThreadInfo, _hangStartCallstack.data(), framesCount, isTruncated
      ) ||
      framesCount == 0) {
    return false;
  }

  // set a null address for the last frame in case of truncated stack
  if (isTruncated) {
    _hangStartCallstack[framesCount - 1] = 0;
  }

  _hangFrameCount = framesCount;
  return true;
} catch (...) {
  // A failed capture must not keep the corresponding event from the SDK.
  return false;
}

bool UiHangDetector::EmitHangEndpoint(
    bool startHang,
    std::chrono::nanoseconds timestamp,
    std::chrono::nanoseconds duration,
    uint64_t generation
) noexcept {
  // Reuse the start stack and view on recovery. If no stack was captured at
  // detection, recovery gets one fresh attempt, still with the same hang ID.
  bool needsView = _hangFrameCount == 0 && CaptureHangStack();
  if (needsView && generation != 0) {
    try {
      RumViewContext view;
      if (_pRumViewContextProvider->TrySnapshotCurrentView(view)) {
        _hangView = std::move(view);
        needsView = false;
      }
    } catch (...) {
      // Fall back to the normal sample path after notification.
    }
  }

  // A hung UI thread may hold the RUM lock. Never let the blocking lookup or
  // sample publication get in the way of notifying the SDK of this endpoint.
  const bool dispatched = DispatchCallback(
      generation, startHang ? WINDOWS_UI_HANG_STARTED : WINDOWS_UI_HANG_ENDED
  );
  AddHangSample(startHang, timestamp, duration, needsView);
  return dispatched;
}

void UiHangDetector::AddHangSample(
    bool startHang,
    std::chrono::nanoseconds timestamp,
    std::chrono::nanoseconds duration,
    bool needsView
) noexcept try {
  if (_hangFrameCount == 0) {
    Log::Debug("UI hang ", startHang ? "start" : "end", " stack capture failed");
    return;
  }
  if (needsView) {
    RumViewContext view;
    if (_pRumViewContextProvider->GetCurrentViewContext(view)) {
      _hangView = std::move(view);
    }
  }
  Sample sample(timestamp, _pThreadInfo, _hangStartCallstack.data(), _hangFrameCount);
  sample.SetRumViewContext(RumViewContext(_hangView));
  _pHangProvider->Add(std::move(sample), duration, startHang, _currentHangId);

  Log::Debug(
      "UI hang ",
      startHang ? "start" : "end",
      " sample added, duration: ",
      duration.count() / 1000000,
      " ms"
  );

  // TODO: figure out if we want to add a Hang count RUM vital
} catch (const std::exception& error) {
  WarnNoexcept("Failed to add a UI hang sample: ", error.what());
} catch (...) {
  WarnNoexcept("Failed to add a UI hang sample.");
}

// Run on the monitored window's thread, called from the message hook
void UiHangDetector::ProcessMessage(const MSG& message) {
  // notify the Detector that its probe message has been processed (i.e. the UI should
  // be responsive); a probe posted by another session is ignored
  if ((message.hwnd == _hWnd) && (message.message == _hangProbeMessageId) &&
      (message.wParam == static_cast<WPARAM>(_sessionId))) {
    auto now = _runtime.GetHighPrecisionTimestamp();
    _processedProbeTimestamp.store(now);
    // The endpoint is timestamped here. Stop labeling and restart wait accounting
    // at acknowledgement, not one watchdog tick later when the sample is emitted.
    if (_pThreadInfo->IsHangDetected()) {
      _pThreadInfo->SetLastWaitSampleTimestamp(now);
      _pThreadInfo->SetCurrentHangId(0);
    }
    _isProcessed.store(true);
  }
}

bool UiHangDetector::PostProbeMessage() {
  _state = WatchdogState::Probing;
  _postProbeTimestamp = _runtime.GetHighPrecisionTimestamp();
  _lastNoHangTimestamp = _postProbeTimestamp;

  // don't forget to reset the state to be ready to detect the next hang
  _initialHangDuration = 0ns;
  _processedProbeTimestamp.store(0ns);
  _isProcessed.store(false);

  if (!_runtime.PostMessageW(
          _hWnd, _hangProbeMessageId, static_cast<WPARAM>(_sessionId), 0
      )) {
    // TODO: should be map this to a hang (i.e. queue might be full)?
    DWORD lastError = ::GetLastError();
    Log::Debug(
        "Failed to post probe message for UI hang detection. Error code: ", lastError
    );

    _state = WatchdogState::None;
    _postProbeTimestamp = 0ns;
    _lastNoHangTimestamp = 0ns;
    return false;
  }

  return true;
}

// implement the watchdog loop to monitor the UI thread responsiveness
void UiHangDetector::WatchdogLoop() {
  uint64_t startedCallbackGeneration = 0;
  for (;;) {
    // detect if the watchdog thread should stop/detect a hang every
    // dd_win_prof::kWatchdogTickMs
    DWORD waitResult =
        _runtime.WaitForSingleObject(_stopEvent, dd_win_prof::kWatchdogTickMs);
    if (waitResult == WAIT_OBJECT_0) {
      break;
    }
    if (waitResult != WAIT_TIMEOUT) {
      WarnNoexcept(
          "Failed to wait for the UI hang watchdog stop event. Result: ",
          waitResult,
          ", error code: ",
          ::GetLastError()
      );
      break;
    }
    // stop even if signaling the stop event failed
    if (_stopRequested.load(std::memory_order_acquire)) {
      break;
    }
    // a probe processed before activation completes would never be observed
    if (_instance.load(std::memory_order_acquire) != this) {
      continue;
    }

    // post a probe message at startup
    if (_state == WatchdogState::None) {
      PostProbeMessage();
    } else if (_state == WatchdogState::Probing) {
      // previous posted probe message has been processed by the UI thread
      auto isProcessed = _isProcessed.load();
      if (isProcessed) {
        // post a new probe message to continue monitoring the UI thread responsiveness
        PostProbeMessage();
      } else {
        // check for hang
        auto now = _runtime.GetHighPrecisionTimestamp();
        auto probingDuration = now - _postProbeTimestamp;
        if (probingDuration >= dd_win_prof::kHangThresholdMs) {
          uint64_t detectionGeneration = 0;
          {
            // Commit the entire transition against the hook's acknowledgement.
            // Never post a message or suspend the UI thread while holding this lock.
            std::lock_guard hookLock(_instanceMutex);
            if (_isProcessed.load()) {
              continue;  // already responsive: no hang, post again next tick
            }
            now = (std::max)(now, _runtime.GetHighPrecisionTimestamp());
            // Take the generation as part of the commit. Taking it after this
            // transition could give a new subscriber a hang it did not observe.
            std::lock_guard callbackLock(_callbackMutex);
            _state = WatchdogState::Hang;
            _hangDetectionTimestamp = now;
            _currentHangId = ++_lastHangId;
            _pThreadInfo->SetCurrentHangId(_currentHangId);
            if (_callback != nullptr) {
              detectionGeneration = _callbackGeneration;
            }
          }

          // we assume that the hang started AFTER the last non-hang check
          // --> it is overcounting at most of 1/2 tick
          _initialHangDuration = now - _lastNoHangTimestamp;
          if (EmitHangEndpoint(true, now, _initialHangDuration, detectionGeneration)) {
            startedCallbackGeneration = detectionGeneration;
          }
        } else {
          // no hang detected yet, but we are still probing the UI thread responsiveness
          _lastNoHangTimestamp = now;
        }
      }
    } else if (_state == WatchdogState::Hang) {
      // check if hang is over
      auto isProcessed = _isProcessed.load();
      if (isProcessed) {
        // so, emit a sample for its ending
        std::chrono::nanoseconds timestamp = _processedProbeTimestamp.load();
        if (timestamp <= _hangDetectionTimestamp) {
          // system_clock has 100 ns resolution and is not monotonic: keep the
          // recovery endpoint strictly after detection with a positive duration.
          timestamp = _hangDetectionTimestamp + 1ns;
        }
        std::chrono::nanoseconds hangDuration = timestamp - _hangDetectionTimestamp;
        EmitHangEndpoint(
            false, timestamp, hangDuration, std::exchange(startedCallbackGeneration, 0)
        );

        // The hook already cleared the sampled marker at timestamp. Retire the
        // detector's copy only after emitting the matching recovery endpoint.
        ClearHang();

        // post a new probe message to continue monitoring the UI thread responsiveness
        PostProbeMessage();
      } else {
        // TODO: should we emit a hang sample on a regular basis to avoid missing a
        // looong one in a profile?
      }
    }
  }
}
