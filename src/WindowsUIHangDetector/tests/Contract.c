// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2026 Datadog, Inc.

#include "dd-windows-ui-hang.h"

#if __has_include("Runtime.h") || __has_include("ProbeState.h")
#error Private detector headers leaked to the client
#endif

typedef struct {
  HANDLE detected;
  HANDLE resume;
  DDUIHangEvent start;
  DDUIHangEvent end;
  DWORD worker;
  int calls;
  int failed;
} Timeline;

static void DD_UI_HANG_CALL OnHang(const DDUIHangEvent* event, void* context) {
  Timeline* timeline = (Timeline*)context;
  ++timeline->calls;
  if (event->size < sizeof(*event)) {
    timeline->failed = 1;
  } else if (event->phase == DD_UI_HANG_DETECTED) {
    timeline->worker = GetCurrentThreadId();
    timeline->start = *event;
    SetEvent(timeline->detected);
    if (WaitForSingleObject(timeline->resume, 5000) != WAIT_OBJECT_0 ||
        event->phase != DD_UI_HANG_DETECTED || event->durationNs != 0) {
      timeline->failed = 1;
    }
  } else {
    timeline->end = *event;
    if (timeline->worker != GetCurrentThreadId()) timeline->failed = 1;
  }
}

int main(void) {
  const DWORD ui = GetCurrentThreadId();
  HWND window =
      CreateWindowW(L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL);
  Timeline timeline = {0};
  timeline.detected = CreateEventW(NULL, TRUE, FALSE, NULL);
  timeline.resume = CreateEventW(NULL, TRUE, FALSE, NULL);
  DDUIHangDetector* detector = NULL;
  if (!window || !timeline.detected || !timeline.resume ||
      DDUIHangCreate(window, OnHang, &timeline, &detector) != DD_UI_HANG_OK ||
      DDUIHangTargetThreadId(detector) != ui ||
      DDUIHangStart(detector) != DD_UI_HANG_OK)
    return 1;

  if (WaitForSingleObject(timeline.detected, 5000) != WAIT_OBJECT_0) return 2;
  MSG msg;
  const uint64_t id = DDUIHangActiveId(detector);
  if (!id || !PeekMessageW(&msg, window, 0xc000, 0xffff, PM_NOREMOVE) ||
      DDUIHangActiveId(detector) != id ||
      !PeekMessageW(&msg, window, 0xc000, 0xffff, PM_REMOVE) ||
      DDUIHangActiveId(detector) != 0)
    return 3;
  SetEvent(timeline.resume);
  if (DDUIHangStop(detector) != DD_UI_HANG_OK ||
      DDUIHangDestroy(detector) != DD_UI_HANG_OK)
    return 4;
  DestroyWindow(window);
  CloseHandle(timeline.resume);
  CloseHandle(timeline.detected);
  if (timeline.failed || timeline.worker == ui || timeline.calls != 2 ||
      timeline.start.token != id || timeline.end.token != id ||
      timeline.start.uiThreadId != ui || timeline.end.uiThreadId != ui ||
      timeline.end.phase != DD_UI_HANG_RECOVERED ||
      timeline.start.postedUnixNs < 1600000000000000000ULL ||
      timeline.start.detectedUnixNs <= timeline.start.postedUnixNs ||
      timeline.end.acknowledgedUnixNs <= timeline.start.detectedUnixNs ||
      timeline.start.elapsedToDetectionNs < 96000000 ||
      timeline.end.durationNs <= timeline.start.elapsedToDetectionNs)
    return 5;
  return 0;
}
