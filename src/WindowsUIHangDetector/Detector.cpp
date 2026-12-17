// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2026 Datadog, Inc.

#include <condition_variable>
#include <cwchar>
#include <memory>

#include "Runtime.h"

using namespace dd_ui_hang;

namespace {
// Reserve the single slot before installing the hook, but publish only when
// both the hook and the watchdog are running. The hook has no context argument.
std::atomic_flag reserved = ATOMIC_FLAG_INIT;
DDUIHangDetector* active = nullptr;  // protected by routing
std::mutex routing;
std::atomic<uintptr_t> generation{0};
thread_local DDUIHangDetector* watchdog = nullptr;
}  // namespace

struct DDUIHangDetector final : ProbeInput {
  Runtime& runtime;
  const HWND window;
  const DWORD threadId;
  const DDUIHangCallback callback;
  void* const context;
  const uintptr_t cookie = ++generation;
  ProbeState state;
  wchar_t tag[64]{};
  UINT message = 0;
  HANDLE stop = nullptr;
  HANDLE target = nullptr;
  PTP_WAIT exitWait = nullptr;
  HHOOK hook = nullptr;
  std::thread worker;
  enum class Startup { Pending, Ready, Published, Failed };
  Startup startup = Startup::Pending;
  std::mutex startupMutex;
  std::condition_variable changed;
  std::atomic<bool> stopping{false};
  bool stopped = false;

  DDUIHangDetector(
      Runtime& runtime,
      HWND window,
      DWORD threadId,
      DDUIHangCallback callback,
      void* context
  )
      : runtime(runtime),
        window(window),
        threadId(threadId),
        callback(callback),
        context(context),
        state(threadId, cookie, *this) {
    // More than one detector may be created for the same window before Start.
    swprintf_s(tag, L"Datadog.WindowsUIHangDetector.%zu", cookie);
  }

  bool IsTarget() const noexcept {
    // A new window can have both the same HWND and the same owning thread.
    return runtime.Owner(window) == threadId &&
           GetPropW(window, tag) == reinterpret_cast<HANDLE>(cookie);
  }

  Timestamp Now() noexcept override { return runtime.Now(); }
  bool Post(Probe probe) noexcept override {
    return runtime.Post(window, message, probe);
  }

  static LRESULT CALLBACK OnMessage(int code, WPARAM action, LPARAM data) {
    if (code == HC_ACTION && action == PM_REMOVE && data) {
      const auto& msg = *reinterpret_cast<const MSG*>(data);
      std::lock_guard lock(routing);
      auto* detector = active;
      if (detector && msg.hwnd == detector->window &&
          msg.message == detector->message &&
          GetCurrentThreadId() == detector->threadId && detector->IsTarget()) {
        detector->state.Acknowledge({msg.wParam, static_cast<uintptr_t>(msg.lParam)});
      }
    }
    return CallNextHookEx(nullptr, code, action, data);
  }

  void Deliver(const std::optional<DDUIHangEvent>& event) {
    if (event) callback(&*event, context);
  }

  static void CALLBACK TargetExited(
      PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT, TP_WAIT_RESULT
  ) noexcept {
    // Delivery may be blocked on the watchdog. Only disarm here; any committed
    // recovery is still drained by the watchdog, never by this wait callback.
    static_cast<DDUIHangDetector*>(context)->state.Disarm();
  }

  bool AwaitPublication() {
    // Validate the wait without delaying Start by a tick. A failed attempt
    // must exit without stopping the reusable probe state.
    const bool ready = runtime.Wait(stop, 0) == WAIT_TIMEOUT;
    std::unique_lock lock(startupMutex);
    startup = ready ? Startup::Ready : Startup::Failed;
    changed.notify_one();
    changed.wait(lock, [&] { return startup != Startup::Ready; });
    return startup == Startup::Published;
  }

  bool Publish() {
    std::unique_lock lock(startupMutex);
    changed.wait(lock, [&] { return startup != Startup::Pending; });
    if (startup == Startup::Ready && IsTarget()) {
      SetThreadpoolWait(exitWait, target, nullptr);
      std::lock_guard route(routing);
      active = this;
      startup = Startup::Published;
    } else {
      startup = Startup::Failed;
    }
    changed.notify_one();
    return startup == Startup::Published;
  }

  static void Run(DDUIHangDetector* detector) noexcept {
    auto& d = *detector;
    if (!d.AwaitPublication()) return;
    watchdog = detector;
    try {
      while (!d.stopping && d.runtime.Wait(d.stop, kTickMs) == WAIT_TIMEOUT) {
        if (d.stopping || !d.IsTarget()) break;
        if (auto event = d.state.Check()) {
          d.Deliver(event);
          // A callback can take arbitrarily long. Recheck before posting again.
          if (d.stopping || !d.IsTarget()) break;
        }
        d.state.TryPost();
      }
      d.Deliver(d.state.Stop());
    } catch (...) {
      // A throwing C++ consumer must not escape the thread entry point.
      d.state.Disarm();
    }
    watchdog = nullptr;
  }

  bool Release() noexcept {
    if (exitWait) {
      SetThreadpoolWait(exitWait, nullptr, nullptr);
      WaitForThreadpoolWaitCallbacks(exitWait, TRUE);
      CloseThreadpoolWait(exitWait);
      exitWait = nullptr;
    }
    // Windows drops thread hooks at exit. The original thread handle, unlike
    // its numeric ID, still identifies that exit even after ID reuse.
    const auto exited = [&] { return WaitForSingleObject(target, 0) == WAIT_OBJECT_0; };
    const bool removed = !hook || exited() || runtime.Remove(hook) || exited();
    {
      // Wait out any hook already accessing this detector. Later notifications
      // see null or a new registration with a different generation.
      std::lock_guard lock(routing);
      active = nullptr;
    }
    if (stop) {
      CloseHandle(stop);
      stop = nullptr;
    }
    if (removed) {
      if (target) CloseHandle(target);
      target = nullptr;
      hook = nullptr;
      reserved.clear();
    }
    return removed;
  }
};

DDUIHangResult dd_ui_hang::Create(
    HWND window,
    DDUIHangCallback callback,
    void* context,
    DDUIHangDetector** detector,
    Runtime& runtime
) noexcept try {
  if (!detector) return DD_UI_HANG_INVALID_ARGUMENT;
  *detector = nullptr;
  if (!window || !callback) return DD_UI_HANG_INVALID_ARGUMENT;
  const DWORD thread = runtime.Owner(window);
  if (!thread) return DD_UI_HANG_INVALID_ARGUMENT;
  auto d =
      std::make_unique<DDUIHangDetector>(runtime, window, thread, callback, context);
  if (!SetPropW(window, d->tag, reinterpret_cast<HANDLE>(d->cookie))) {
    return DD_UI_HANG_FAILED;
  }
  *detector = d.release();
  return DD_UI_HANG_OK;
} catch (...) {
  return DD_UI_HANG_FAILED;
}

DDUIHangResult DD_UI_HANG_CALL DDUIHangCreate(
    HWND window, DDUIHangCallback callback, void* context, DDUIHangDetector** detector
) noexcept {
  static Runtime runtime;
  return Create(window, callback, context, detector, runtime);
}

uint32_t DD_UI_HANG_CALL DDUIHangTargetThreadId(const DDUIHangDetector* d) noexcept {
  return d ? d->threadId : 0;
}

uint64_t DD_UI_HANG_CALL DDUIHangActiveId(const DDUIHangDetector* d) noexcept {
  return d ? d->state.ActiveId() : 0;
}

DDUIHangResult DD_UI_HANG_CALL DDUIHangStart(DDUIHangDetector* d) noexcept {
  if (!d) return DD_UI_HANG_INVALID_ARGUMENT;
  if (d->stopping || d->worker.joinable()) return DD_UI_HANG_INVALID_STATE;
  if (d->hook && !d->Release()) return DD_UI_HANG_FAILED;  // retry failed rollback
  if (!d->IsTarget()) return DD_UI_HANG_INVALID_ARGUMENT;
  if (reserved.test_and_set()) return DD_UI_HANG_BUSY;
  try {
    d->message = d->runtime.RegisterProbe();
    if (d->message) d->stop = d->runtime.CreateStopEvent();
    if (d->stop) d->target = d->runtime.OpenTarget(d->threadId);
    if (d->target)
      d->exitWait = d->runtime.CreateExitWait(DDUIHangDetector::TargetExited, d);
    if (d->exitWait)
      d->hook = d->runtime.Install(d->threadId, DDUIHangDetector::OnMessage);
    if (d->hook && d->IsTarget()) {
      d->startup = DDUIHangDetector::Startup::Pending;
      d->worker = d->runtime.Launch(DDUIHangDetector::Run, d);
      if (d->worker.joinable()) {
        if (d->Publish()) return DD_UI_HANG_OK;
        d->worker.join();
      }
    }
  } catch (...) {
    // Thread creation can throw. Roll back without publishing the detector.
  }
  d->Release();
  return DD_UI_HANG_FAILED;
}

DDUIHangResult DD_UI_HANG_CALL DDUIHangStop(DDUIHangDetector* d) noexcept try {
  if (!d) return DD_UI_HANG_INVALID_ARGUMENT;
  if (watchdog == d) return DD_UI_HANG_INVALID_STATE;
  if (d->stopped) return DD_UI_HANG_OK;
  d->stopping = true;
  if (d->worker.joinable()) {
    d->state.Disarm();
    d->runtime.Signal(d->stop);
    d->worker.join();
  }
  if (d->hook && !d->Release()) return DD_UI_HANG_FAILED;
  const auto cookie = reinterpret_cast<HANDLE>(d->cookie);
  if (GetPropW(d->window, d->tag) == cookie) {
    d->runtime.RemoveTag(d->window, d->tag);
    // The UI thread may have exited between the lookup and removal.
    if (GetPropW(d->window, d->tag) == cookie) return DD_UI_HANG_FAILED;
  }
  d->stopped = true;
  return DD_UI_HANG_OK;
} catch (...) {
  return DD_UI_HANG_FAILED;
}

DDUIHangResult DD_UI_HANG_CALL DDUIHangDestroy(DDUIHangDetector* d) noexcept {
  if (!d) return DD_UI_HANG_INVALID_ARGUMENT;
  if (!d->stopped) return DD_UI_HANG_INVALID_STATE;
  delete d;
  return DD_UI_HANG_OK;
}
