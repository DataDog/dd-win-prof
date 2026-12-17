// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2026 Datadog, Inc.

#include <cstdio>

#include "dd-windows-ui-hang.h"

namespace {
void Check(bool condition, int line) {
  if (!condition) {
    std::fprintf(stderr, "Detector consumer failed at line %d\n", line);
    ExitProcess(1);
  }
}
#define CHECK(condition) Check((condition), __LINE__)

struct Session {
  DDUIHangDetector* detector = nullptr;
  HANDLE detected = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  DWORD ui = GetCurrentThreadId();
  int calls = 0;
};

void DD_UI_HANG_CALL OnHang(const DDUIHangEvent* event, void* context) {
  auto& session = *static_cast<Session*>(context);
  CHECK(event->size >= sizeof(*event));
  CHECK(event->uiThreadId == session.ui && GetCurrentThreadId() != session.ui);
  CHECK(DDUIHangStop(session.detector) == DD_UI_HANG_INVALID_STATE);
  ++session.calls;
  if (event->phase == DD_UI_HANG_DETECTED) {
    CHECK(DDUIHangActiveId(session.detector) == event->token);
    SetEvent(session.detected);
  } else {
    CHECK(event->phase == DD_UI_HANG_RECOVERED);
    CHECK(DDUIHangActiveId(session.detector) == 0);
  }
}
}  // namespace

int main() {
  const auto window = CreateWindowW(
      L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr
  );
  CHECK(window);
  uint64_t previous = 0;
  for (int pass = 0; pass < 2; ++pass) {
    Session session;
    auto& detector = session.detector;
    CHECK(DDUIHangCreate(window, OnHang, &session, &detector) == DD_UI_HANG_OK);
    CHECK(DDUIHangStart(detector) == DD_UI_HANG_OK);
    CHECK(WaitForSingleObject(session.detected, 5000) == WAIT_OBJECT_0);
    const auto id = DDUIHangActiveId(detector);
    CHECK(id > previous);
    previous = id;
    // Leave the first probe queued through stop, then remove it during the
    // second episode. Only the second probe can acknowledge that episode.
    if (pass) {
      MSG msg{};
      CHECK(PeekMessageW(&msg, window, 0xc000, 0xffff, PM_REMOVE));
      CHECK(DDUIHangActiveId(detector) == id);
      CHECK(PeekMessageW(&msg, window, 0xc000, 0xffff, PM_REMOVE));
      CHECK(DDUIHangActiveId(detector) == 0);
    }
    CHECK(DDUIHangStop(detector) == DD_UI_HANG_OK);
    CHECK(DDUIHangActiveId(detector) == 0 && session.calls == 1 + pass);
    CHECK(DDUIHangDestroy(detector) == DD_UI_HANG_OK);
    CloseHandle(session.detected);
  }
  DestroyWindow(window);
}
