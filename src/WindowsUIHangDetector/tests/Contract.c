// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2026 Datadog, Inc.

#include <Windows.h>

#include "dd-windows-ui-hang.h"

static void DD_UI_HANG_CALL OnHang(const DDUIHangEvent* event, void* context) {
  if (event->size >= sizeof(DDUIHangEvent)) {
    *(uint64_t*)context = event->token;
  }
}

DDUIHangResult CompileContract(HWND window) {
  DDUIHangDetector* detector = NULL;
  uint64_t token = 0;
  DDUIHangResult result = DDUIHangCreate(window, OnHang, &token, &detector);
  if (result != DD_UI_HANG_OK) return result;
  if (DDUIHangTargetThreadId(detector) && DDUIHangStart(detector) == DD_UI_HANG_OK) {
    (void)DDUIHangActiveId(detector);
    (void)DDUIHangStop(detector);
  }
  return DDUIHangDestroy(detector);
}
