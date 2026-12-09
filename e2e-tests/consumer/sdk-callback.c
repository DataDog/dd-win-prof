// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal/dd-win-rum-private.h"

_Static_assert(
    offsetof(ProfilingData, reserved) == offsetof(ProfilingData, is_last) + 1,
    "reserved must immediately follow is_last"
);
_Static_assert(sizeof(((ProfilingData*)0)->reserved) == 7, "reserved must be 7 bytes");
_Static_assert(
    sizeof(ProfilingData) ==
        offsetof(ProfilingData, reserved) + sizeof(((ProfilingData*)0)->reserved),
    "ProfilingData must not have implicit tail padding"
);
_Static_assert(WINDOWS_UI_HANG_STARTED == 1, "wrong hang-start event");
_Static_assert(WINDOWS_UI_HANG_ENDED == 2, "wrong hang-end event");

typedef struct CallbackContext {
  uint8_t* bytes;
  size_t size;
  int64_t start_unix_time_ms;
  int64_t end_unix_time_ms;
  uint32_t result;
  uint8_t is_last;
  int allocation_failed;
  int reserved_zero;
  int calls;
} CallbackContext;

static void DD_WIN_PROF_CALL
CaptureProfile(const ProfilingData* data, void* user_data) {
  CallbackContext* context = (CallbackContext*)user_data;
  uint8_t* copy = NULL;
  context->calls++;
  context->result = data->result;
  context->is_last = data->is_last;
  context->start_unix_time_ms = data->start_unix_time_ms;
  context->end_unix_time_ms = data->end_unix_time_ms;
  context->reserved_zero = 1;
  for (size_t i = 0; i < sizeof(data->reserved); i++) {
    if (data->reserved[i] != 0) {
      context->reserved_zero = 0;
    }
  }
  if (data->result != 0 || data->pprof_size == 0) {
    return;
  }
  copy = (uint8_t*)malloc(data->pprof_size);
  if (copy == NULL) {
    context->allocation_failed = 1;
    return;
  }
  memcpy(copy, data->pprof_bytes, data->pprof_size);
  context->bytes = copy;
  context->size = data->pprof_size;
}

typedef struct HangEvent {
  uint64_t id;
  uint32_t event;
  void* user_data;
  DWORD thread_id;
} HangEvent;

// Keep the recorder independent of user_data so a wrong pointer fails validation
// instead of being dereferenced. Only the watchdog writes; read after stop.
static struct {
  HangEvent events[3];
  HANDLE ready[2];
  size_t count;
} hangs;

static void DD_WIN_PROF_CALL
OnWindowHang(uint64_t hang_id, uint32_t event, void* user_data) {
  size_t index = hangs.count++;
  if (index < sizeof(hangs.events) / sizeof(hangs.events[0])) {
    hangs.events[index] = (HangEvent){hang_id, event, user_data, GetCurrentThreadId()};
  }
  if (index < sizeof(hangs.ready) / sizeof(hangs.ready[0])) {
    SetEvent(hangs.ready[index]);
  }
}

static int TriggerHang(HWND window, void* user_data) {
  UINT probe = RegisterWindowMessageW(L"DD_HANG_PROBE_MSG");
  hangs.ready[0] = CreateEventW(NULL, TRUE, FALSE, NULL);
  hangs.ready[1] = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (window == NULL || !probe || hangs.ready[0] == NULL || hangs.ready[1] == NULL ||
      !RegisterWindowsUIHangCallback(OnWindowHang, NULL) || MonitorWindowHangs(NULL) ||
      !RegisterWindowsUIHangCallback(NULL, NULL) ||
      !RegisterWindowsUIHangCallback(NULL, NULL) ||
      RegisterWindowsUIHangCallback(NULL, user_data) ||
      !RegisterWindowsUIHangCallback(OnWindowHang, user_data) ||
      RegisterWindowsUIHangCallback(OnWindowHang, NULL) ||
      !MonitorWindowHangs(window) ||
      RegisterWindowsUIHangCallback(OnWindowHang, NULL) ||
      RegisterWindowsUIHangCallback(NULL, NULL)) {
    return 0;
  }

  // Keep the first probe queued until STARTED. Removing it acknowledges the
  // probe in the DLL's message hook and lets the watchdog deliver ENDED.
  MSG message;
  return WaitForSingleObject(hangs.ready[0], 10000) == WAIT_OBJECT_0 &&
         PeekMessageW(&message, window, probe, probe, PM_REMOVE) &&
         WaitForSingleObject(hangs.ready[1], 10000) == WAIT_OBJECT_0;
}

static int CheckHangEvents(void* user_data) {
  const HangEvent* start = &hangs.events[0];
  const HangEvent* end = &hangs.events[1];
  const HangEvent* next = &hangs.events[2];
  // The next probe may time out before StopProfiler reaches the watchdog. The
  // UI does not pump that probe, so only a distinct STARTED can follow the pair.
  int valid_count =
      hangs.count == 2 ||
      (hangs.count == 3 && next->event == WINDOWS_UI_HANG_STARTED && next->id != 0 &&
       next->id != start->id && next->user_data == user_data &&
       next->thread_id == start->thread_id);
  return valid_count && start->event == WINDOWS_UI_HANG_STARTED &&
         end->event == WINDOWS_UI_HANG_ENDED && start->id != 0 &&
         end->id == start->id && start->user_data == user_data &&
         end->user_data == user_data && start->thread_id != GetCurrentThreadId() &&
         end->thread_id == start->thread_id;
}

int main(void) {
  CallbackContext context = {0};
  ProfilerConfig config = {0};
  int success = 0;
  config.size = sizeof(config);
  config.noEnvVars = true;
  config.uploadIntervalSeconds = 3600;

  if (RegisterWindowsUIHangCallback(OnWindowHang, &context) ||
      RegisterWindowsUIHangCallback(NULL, NULL)) {
    fprintf(stderr, "C UI hang callback changed before profiler start\n");
    return 1;
  }
  if (!SetupProfilingDataCallback(CaptureProfile, &context)) {
    fprintf(stderr, "Failed to register C callback\n");
    return 1;
  }
  if (!SetupProfiler(&config) || !StartProfiler()) {
    fprintf(stderr, "Failed to configure or start profiler\n");
    SetupProfilingDataCallback(NULL, NULL);
    return 1;
  }
  HWND window = CreateWindowExW(
      0, L"STATIC", NULL, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL
  );
  int hang_registration_ok = TriggerHang(window, &context);
  StopProfiler();
  for (size_t i = 0; i < 2; ++i) {
    if (hangs.ready[i] != NULL) {
      CloseHandle(hangs.ready[i]);
    }
  }
  if (window != NULL) {
    DestroyWindow(window);
  }
  hang_registration_ok = hang_registration_ok && CheckHangEvents(&context) &&
                         !RegisterWindowsUIHangCallback(NULL, NULL) &&
                         !RegisterWindowsUIHangCallback(OnWindowHang, &context);
  if (!hang_registration_ok) {
    fprintf(stderr, "C UI hang callback validation failed\n");
  }
  if (!SetupProfilingDataCallback(NULL, NULL)) {
    fprintf(stderr, "Failed to unregister C callback\n");
    free(context.bytes);
    return 1;
  }

  success = context.calls == 1 && !context.allocation_failed && context.result == 0 &&
            context.is_last && context.reserved_zero && context.size >= 4 &&
            context.bytes[0] == 0x28 && context.bytes[1] == 0xb5 &&
            context.bytes[2] == 0x2f && context.bytes[3] == 0xfd &&
            context.start_unix_time_ms > 0 &&
            context.end_unix_time_ms >= context.start_unix_time_ms;
  free(context.bytes);
  if (!success) {
    fprintf(stderr, "C callback result validation failed\n");
    return 1;
  }
  return hang_registration_ok ? 0 : 1;
}
