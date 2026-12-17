// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2026 Datadog, Inc.

#include <cstdio>
#include <cwchar>
#include <future>

#include "Runtime.h"

namespace {
using namespace dd_ui_hang;
using namespace std::chrono_literals;

#define CHECK(condition)                                                   \
  do {                                                                     \
    if (!(condition)) {                                                    \
      std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
      ExitProcess(1);                                                      \
    }                                                                      \
  } while (false)

struct Event {
  HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  ~Event() { CloseHandle(handle); }
  void Set() { CHECK(SetEvent(handle)); }
  void Wait() { CHECK(WaitForSingleObject(handle, 5000) == WAIT_OBJECT_0); }
};

enum class Fail {
  None,
  Owner,
  Register,
  Event,
  Target,
  ExitWait,
  Hook,
  ThrowHook,
  ReplaceTag,
  Thread,
  NoThread,
  FirstWait,
  Post,
  Wait,
  Signal,
  Remove,
  WindowGone,
  RemoveTag
};

// A real UI window and watchdog, but manually advanced ticks and removable
// messages. Each completed tick hands control back at the next wait.
struct Session final : Runtime {
  HWND window = CreateWindowW(
      L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr
  );
  DWORD ui = GetCurrentThreadId();
  DDUIHangDetector* d = nullptr;
  HOOKPROC hook = nullptr;
  bool installed = false;
  Fail fail = Fail::None;
  MSG msg{};
  int posts = 0;
  uint64_t time = 0;
  Event tick, waiting, signaled, exited, removed;
  Event blocked, resume;
  bool blockPost = false;
  bool blockHook = false;
  bool blockCommit = false;
  uint32_t blockPhase = 0;
  DDUIHangEvent events[2]{};
  int calls = 0;

  Session() {
    CHECK(Create(window, Callback, this, &d, *this) == DD_UI_HANG_OK);
    CHECK(DDUIHangTargetThreadId(d) == ui);
  }

  ~Session() {
    if (d) {
      CHECK(DDUIHangStop(d) == DD_UI_HANG_OK);
      CHECK(DDUIHangDestroy(d) == DD_UI_HANG_OK);
    }
    CHECK(!installed);
    if (window) DestroyWindow(window);
  }

  void Start() {
    CHECK(DDUIHangStart(d) == DD_UI_HANG_OK);
    waiting.Wait();  // first regular wait after publication
    CHECK(posts == 0);
  }
  void Tick() {
    tick.Set();
    waiting.Wait();
  }
  void Park() {
    blocked.Set();
    resume.Wait();
  }
  void Notify(MSG message, WPARAM action = PM_REMOVE) {
    hook(HC_ACTION, action, reinterpret_cast<LPARAM>(&message));
  }

  DWORD Owner(HWND target) noexcept override {
    if (GetCurrentThreadId() == ui) {
      if (blockHook) Park();
      if (blockCommit) resume.Set();  // let the watchdog commit as the hook enters
    }
    return fail == Fail::Owner ? ui + 1 : Runtime::Owner(target);
  }
  UINT RegisterProbe() noexcept override { return fail == Fail::Register ? 0 : 0xcafe; }
  HANDLE CreateStopEvent() noexcept override {
    return fail == Fail::Event ? nullptr : Runtime::CreateStopEvent();
  }
  HANDLE OpenTarget(DWORD tid) noexcept override {
    return fail == Fail::Target ? nullptr : Runtime::OpenTarget(tid);
  }
  PTP_WAIT CreateExitWait(PTP_WAIT_CALLBACK callback, void* context) noexcept override {
    return fail == Fail::ExitWait ? nullptr
                                  : Runtime::CreateExitWait(callback, context);
  }
  wchar_t tag[64]{};
  void FindTag() {
    EnumPropsExW(
        window,
        [](HWND, LPWSTR key, HANDLE, ULONG_PTR context) -> int {
          constexpr wchar_t prefix[] = L"Datadog.WindowsUIHangDetector.";
          if (!IS_INTRESOURCE(key) && wcsncmp(key, prefix, _countof(prefix) - 1) == 0) {
            wcscpy_s(reinterpret_cast<Session*>(context)->tag, key);
            return FALSE;
          }
          return TRUE;
        },
        reinterpret_cast<LPARAM>(this)
    );
    CHECK(tag[0] && GetPropW(window, tag));
  }
  void ReplaceTag() {
    // Simulate an HWND reused on the same thread by changing only its cookie.
    FindTag();
    CHECK(SetPropW(window, tag, this));
    CHECK(GetWindowThreadProcessId(window, nullptr) == ui);
  }
  void RemoveTag(HWND target, LPCWSTR key) noexcept override {
    if (fail == Fail::RemoveTag) return;
    if (fail == Fail::WindowGone) {
      CHECK(DestroyWindow(target));  // after Stop checked the cookie
      window = nullptr;
    }
    Runtime::RemoveTag(target, key);
  }
  HHOOK Install(DWORD tid, HOOKPROC proc) override {
    CHECK(!installed && tid == ui);
    if (fail == Fail::ThrowHook) throw 1;
    if (fail == Fail::Hook) return nullptr;
    installed = true;
    hook = proc;
    if (fail == Fail::ReplaceTag) ReplaceTag();
    return reinterpret_cast<HHOOK>(this);
  }
  bool Remove(HHOOK h) noexcept override {
    CHECK(installed && h == reinterpret_cast<HHOOK>(this));
    if (fail == Fail::Remove) return false;
    installed = false;
    removed.Set();
    return true;
  }
  std::thread Launch(
      void (*run)(DDUIHangDetector*), DDUIHangDetector* detector
  ) override {
    if (fail == Fail::Thread) throw 1;
    if (fail == Fail::NoThread) return {};
    std::thread thread([=] {
      run(detector);
      exited.Set();
    });
    waiting.Wait();
    if (fail == Fail::FirstWait) {
      tick.Set();
      exited.Wait();  // thread is joinable but already dead before Launch returns
    } else {
      Tick();  // the watchdog must not post before Launch returns
    }
    CHECK(posts == 0);
    return thread;
  }
  DWORD Wait(HANDLE stop, DWORD milliseconds) noexcept override {
    HANDLE handles[] = {stop, tick.handle};
    waiting.Set();
    const auto result = WaitForMultipleObjects(2, handles, FALSE, 5000);
    if (result == WAIT_OBJECT_0) return result;
    CHECK(result == WAIT_OBJECT_0 + 1);
    if (milliseconds == 0) {
      if (fail == Fail::FirstWait) return WAIT_FAILED;
      waiting.Set();  // startup tick completed; publication can proceed
      return WAIT_TIMEOUT;
    }
    CHECK(milliseconds == kTickMs);
    return fail == Fail::Wait ? WAIT_FAILED : WAIT_TIMEOUT;
  }
  void Signal(HANDLE stop) noexcept override {
    signaled.Set();
    if (fail == Fail::Signal)
      tick.Set();
    else
      Runtime::Signal(stop);
  }
  Timestamp Now() noexcept override {
    if (blockCommit && GetCurrentThreadId() != ui) Park();
    return {time, time + 1};
  }
  bool Post(HWND target, UINT message, Probe probe) noexcept override {
    CHECK(target == window && message == 0xcafe);
    msg = {window, message, probe.generation, static_cast<LPARAM>(probe.sequence)};
    ++posts;
    if (blockPost) Park();
    return fail != Fail::Post;
  }
  static void DD_UI_HANG_CALL Callback(const DDUIHangEvent* event, void* context) {
    auto& s = *static_cast<Session*>(context);
    CHECK(s.calls < 2 && event->uiThreadId == s.ui && GetCurrentThreadId() != s.ui);
    CHECK(DDUIHangStop(s.d) == DD_UI_HANG_INVALID_STATE);
    s.events[s.calls++] = *event;
    if (s.blockPhase == event->phase) s.Park();
    CHECK(s.events[s.calls - 1].phase == event->phase);
  }
};

void InvalidTargetsAndRollback() {
  DDUIHangDetector* d = nullptr;
  CHECK(
      DDUIHangCreate(nullptr, Session::Callback, nullptr, &d) ==
      DD_UI_HANG_INVALID_ARGUMENT
  );
  CHECK(
      DDUIHangCreate(GetDesktopWindow(), Session::Callback, nullptr, &d) ==
      DD_UI_HANG_INVALID_ARGUMENT
  );
  CHECK(!d && !DDUIHangActiveId(d) && !DDUIHangTargetThreadId(d));
  CHECK(DDUIHangStart(d) == DD_UI_HANG_INVALID_ARGUMENT);
  CHECK(DDUIHangStop(d) == DD_UI_HANG_INVALID_ARGUMENT);
  CHECK(DDUIHangDestroy(d) == DD_UI_HANG_INVALID_ARGUMENT);
  for (auto fail :
       {Fail::Owner,
        Fail::Register,
        Fail::Event,
        Fail::Target,
        Fail::ExitWait,
        Fail::Hook,
        Fail::ThrowHook,
        Fail::Thread,
        Fail::NoThread,
        Fail::FirstWait}) {
    Session s;
    CHECK(
        DDUIHangCreate(s.window, nullptr, nullptr, &d) == DD_UI_HANG_INVALID_ARGUMENT
    );
    s.fail = fail;
    CHECK(DDUIHangStart(s.d) != DD_UI_HANG_OK);
    CHECK(!s.installed && !s.posts && !s.calls);
    s.fail = Fail::None;
    s.Start();
    s.Tick();
    CHECK(s.posts == 1);
    CHECK(DDUIHangStart(s.d) == DD_UI_HANG_INVALID_STATE);
    CHECK(DDUIHangDestroy(s.d) == DD_UI_HANG_INVALID_STATE);
    Session other;
    CHECK(DDUIHangStart(other.d) == DD_UI_HANG_BUSY);
    CHECK(DDUIHangStop(s.d) == DD_UI_HANG_OK);
    CHECK(DDUIHangStop(s.d) == DD_UI_HANG_OK);
    CHECK(DDUIHangStart(s.d) == DD_UI_HANG_INVALID_STATE);
    other.Start();
  }
}

void StopDuringTagRemoval() {
  Session gone;
  gone.Start();
  gone.fail = Fail::WindowGone;
  CHECK(DDUIHangStop(gone.d) == DD_UI_HANG_OK);
  CHECK(!gone.window);

  Session retry;
  retry.FindTag();
  retry.fail = Fail::RemoveTag;
  CHECK(DDUIHangStop(retry.d) == DD_UI_HANG_FAILED);
  CHECK(GetPropW(retry.window, retry.tag));
  CHECK(DDUIHangDestroy(retry.d) == DD_UI_HANG_INVALID_STATE);
  retry.fail = Fail::None;
  CHECK(DDUIHangStop(retry.d) == DD_UI_HANG_OK);
  CHECK(!GetPropW(retry.window, retry.tag));
}

void StopUnusedDetector() {
  Session unused;
  unused.FindTag();
  CHECK(DDUIHangStop(unused.d) == DD_UI_HANG_OK);
  CHECK(!GetPropW(unused.window, unused.tag));
  CHECK(DDUIHangStop(unused.d) == DD_UI_HANG_OK);
  CHECK(DDUIHangStart(unused.d) == DD_UI_HANG_INVALID_STATE);
  CHECK(DDUIHangDestroy(unused.d) == DD_UI_HANG_OK);
  unused.d = nullptr;
  CHECK(!unused.hook && !unused.posts && !unused.calls);
}

void UnusedDetectorTouchesNothing() {
  StopUnusedDetector();
  Session active;
  active.Start();
  active.Tick();
  active.time = kThresholdNs;
  active.Tick();
  const auto token = DDUIHangActiveId(active.d);
  CHECK(token);
  StopUnusedDetector();
  CHECK(active.installed && DDUIHangActiveId(active.d) == token);
  Session other;
  CHECK(DDUIHangStart(other.d) == DD_UI_HANG_BUSY);
  active.Notify(active.msg);
  CHECK(!DDUIHangActiveId(active.d));
  active.Tick();
  CHECK(active.calls == 2 && active.events[1].token == token && active.posts == 2);
}

void FilterAndRetry() {
  Session s;
  s.Start();
  s.fail = Fail::Post;
  s.Tick();
  s.fail = Fail::None;
  s.time = kThresholdNs;
  s.Tick();
  CHECK(!s.calls && s.posts == 2);
  MSG wrong = s.msg;
  wrong.hwnd = GetDesktopWindow();
  s.Notify(wrong);
  wrong = s.msg;
  ++wrong.message;
  s.Notify(wrong);
  wrong = s.msg;
  ++wrong.wParam;
  s.Notify(wrong);
  s.Notify(s.msg, PM_NOREMOVE);
  s.time += kThresholdNs;
  s.Tick();
  CHECK(s.posts == 2 && s.calls == 1 && DDUIHangActiveId(s.d) != 0);
  s.fail = Fail::Owner;
  s.tick.Set();
  s.exited.Wait();
  CHECK(!DDUIHangActiveId(s.d) && s.calls == 1);
  s.Notify(s.msg);
  s.fail = Fail::Remove;
  CHECK(DDUIHangStop(s.d) == DD_UI_HANG_FAILED);
  CHECK(DDUIHangDestroy(s.d) == DD_UI_HANG_INVALID_STATE);
  s.fail = Fail::None;
  CHECK(DDUIHangStop(s.d) == DD_UI_HANG_OK);
  CHECK(DDUIHangDestroy(s.d) == DD_UI_HANG_OK);
  s.d = nullptr;
  s.Notify(s.msg);  // a late hook cannot touch freed state
}

void WindowIdentityChanged() {
  for (bool duringInstall : {true, false}) {
    Session s;
    if (duringInstall) {
      s.fail = Fail::ReplaceTag;
      CHECK(DDUIHangStart(s.d) == DD_UI_HANG_FAILED);
      CHECK(!s.installed && !s.posts && !s.calls);
      Session other;
      other.Start();  // rollback also released the registration slot
    } else {
      s.Start();
      s.Tick();
      s.time = kThresholdNs;
      s.Tick();
      CHECK(DDUIHangActiveId(s.d));
      s.ReplaceTag();
      s.Notify(s.msg);
      s.tick.Set();
      s.exited.Wait();
      CHECK(!DDUIHangActiveId(s.d) && s.calls == 1);
      CHECK(s.events[0].phase == DD_UI_HANG_DETECTED);
    }
    CHECK(DDUIHangStop(s.d) == DD_UI_HANG_OK);
    CHECK(RemovePropW(s.window, s.tag) == &s);
  }
}

void TargetThreadExit(bool blockDelivery) {
  Event created, quit;
  struct Delivery {
    Event detected, resume;
    int calls = 0;
  } delivery;
  if (!blockDelivery) delivery.resume.Set();
  HWND window = nullptr;
  std::thread ui([&] {
    window = CreateWindowW(
        L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr
    );
    created.Set();
    quit.Wait();  // unexpected thread exit also destroys its window
  });
  created.Wait();
  DDUIHangDetector* d = nullptr;
  auto callback = [](const DDUIHangEvent* event, void* context) {
    CHECK(event->phase == DD_UI_HANG_DETECTED);
    auto& delivery = *static_cast<Delivery*>(context);
    ++delivery.calls;
    delivery.detected.Set();
    CHECK(WaitForSingleObject(delivery.resume.handle, 10000) == WAIT_OBJECT_0);
  };
  CHECK(DDUIHangCreate(window, callback, &delivery, &d) == DD_UI_HANG_OK);
  CHECK(DDUIHangStart(d) == DD_UI_HANG_OK);
  delivery.detected.Wait();
  CHECK(DDUIHangActiveId(d));
  quit.Set();
  ui.join();
  const auto deadline = GetTickCount64() + 5000;
  while (DDUIHangActiveId(d) && GetTickCount64() < deadline) Sleep(1);
  const bool cleared = !DDUIHangActiveId(d);
  delivery.resume.Set();
  CHECK(DDUIHangStop(d) == DD_UI_HANG_OK);
  CHECK(DDUIHangDestroy(d) == DD_UI_HANG_OK);
  CHECK(cleared && delivery.calls == 1);
}

void RecoveryDuringDetectionResumesProbing() {
  Session s;
  s.blockPhase = DD_UI_HANG_DETECTED;
  s.Start();
  s.Tick();
  const auto first = s.msg;
  s.time = kThresholdNs;
  s.tick.Set();
  s.blocked.Wait();
  const auto token = DDUIHangActiveId(s.d);
  CHECK(token && s.calls == 1 && s.events[0].token == token);
  CHECK(s.events[0].phase == DD_UI_HANG_DETECTED);
  s.Notify(first);
  CHECK(!DDUIHangActiveId(s.d));
  s.resume.Set();
  s.waiting.Wait();
  CHECK(s.calls == 1 && s.posts == 1);
  s.Tick();  // ordinary Check, not the shutdown drain
  CHECK(s.calls == 2 && s.events[1].phase == DD_UI_HANG_RECOVERED);
  CHECK(s.events[1].token == token);
  CHECK(s.posts == 2 && s.msg.lParam != first.lParam);
  s.Notify(s.msg);
  s.Tick();
  CHECK(s.posts == 3 && s.calls == 2);
}

void StopDuringDelivery(uint32_t phase, bool acknowledge) {
  Session s;
  s.blockPhase = phase;
  s.Start();
  s.Tick();
  s.time = kThresholdNs;
  if (phase == DD_UI_HANG_DETECTED) {
    s.tick.Set();
    s.blocked.Wait();
    CHECK(DDUIHangActiveId(s.d) == s.events[0].token && s.events[0].token);
    if (acknowledge) s.Notify(s.msg);
  } else {
    s.Tick();
    s.Notify(s.msg);
    s.tick.Set();
    s.blocked.Wait();
  }
  if (acknowledge) CHECK(!DDUIHangActiveId(s.d));
  auto stop = std::async(std::launch::async, [&] { return DDUIHangStop(s.d); });
  s.signaled.Wait();
  CHECK(!DDUIHangActiveId(s.d) && stop.wait_for(0ms) == std::future_status::timeout);
  s.Notify(s.msg);  // after disarm, cannot manufacture a recovery
  s.resume.Set();
  CHECK(stop.wait_for(5s) == std::future_status::ready);
  CHECK(stop.get() == DD_UI_HANG_OK);
  CHECK(s.calls == (acknowledge ? 2 : 1) && s.events[0].phase == DD_UI_HANG_DETECTED);
  if (acknowledge) {
    CHECK(s.events[1].phase == DD_UI_HANG_RECOVERED);
    CHECK(s.events[1].token == s.events[0].token);
  }
}

void CommitAndHook() {
  Session s;
  s.Start();
  s.Tick();
  s.time = kThresholdNs;
  s.Notify(s.msg);  // UI wins before commit
  s.Tick();
  CHECK(!s.calls && s.posts == 2);
  s.time += kThresholdNs;
  s.blockCommit = true;
  s.tick.Set();
  s.blocked.Wait();  // watchdog now owns the transition lock
  CHECK(!DDUIHangActiveId(s.d));
  s.Notify(s.msg);
  CHECK(!DDUIHangActiveId(s.d));
  CHECK(DDUIHangStop(s.d) == DD_UI_HANG_OK);
  CHECK(
      s.calls == 2 && s.events[0].phase == DD_UI_HANG_DETECTED &&
      s.events[1].phase == DD_UI_HANG_RECOVERED
  );
}

void Teardown() {
  for (auto failure : {Fail::Wait, Fail::Signal}) {
    Session s;
    s.Start();
    s.Tick();
    s.fail = failure;
    if (failure == Fail::Wait) {
      s.tick.Set();
      s.exited.Wait();
    }
    CHECK(DDUIHangStop(s.d) == DD_UI_HANG_OK);
    CHECK(!s.installed && s.posts == 1);
  }
  {
    Session s;
    s.Start();
    s.blockPost = true;
    s.tick.Set();
    s.blocked.Wait();
    auto stop = std::async(std::launch::async, [&] { return DDUIHangStop(s.d); });
    s.signaled.Wait();
    s.Notify(s.msg);  // join cannot hold routing
    s.resume.Set();
    CHECK(stop.get() == DD_UI_HANG_OK);
  }
  {
    Session s;
    s.Start();
    s.Tick();
    s.blockHook = true;
    auto stop = std::async(std::launch::async, [&] {
      s.blocked.Wait();
      return DDUIHangStop(s.d);
    });
    bool waitedForHook = false;
    std::thread release([&] {
      const auto result = WaitForSingleObject(s.removed.handle, 3000);
      waitedForHook = result == WAIT_OBJECT_0 &&
                      stop.wait_for(100ms) == std::future_status::timeout;
      s.resume.Set();
    });
    s.Notify(s.msg);
    release.join();
    CHECK(stop.wait_for(5s) == std::future_status::ready);
    CHECK(stop.get() == DD_UI_HANG_OK);
    CHECK(DDUIHangDestroy(s.d) == DD_UI_HANG_OK);
    s.d = nullptr;
    CHECK(waitedForHook);
  }
}
}  // namespace

int main() {
  InvalidTargetsAndRollback();
  StopDuringTagRemoval();
  UnusedDetectorTouchesNothing();
  FilterAndRetry();
  WindowIdentityChanged();
  TargetThreadExit(false);
  TargetThreadExit(true);
  Teardown();
  RecoveryDuringDetectionResumesProbing();
  for (int i = 0; i < 10; ++i) {
    CommitAndHook();
    StopDuringDelivery(DD_UI_HANG_DETECTED, true);
    StopDuringDelivery(DD_UI_HANG_DETECTED, false);
    StopDuringDelivery(DD_UI_HANG_RECOVERED, true);
  }
}
