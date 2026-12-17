// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2026 Datadog, Inc.

#pragma once

#include <Windows.h>
#include <stdint.h>

#define DD_UI_HANG_CALL __cdecl
#ifdef __cplusplus
#define DD_UI_HANG_NOEXCEPT noexcept
extern "C" {
#else
#define DD_UI_HANG_NOEXCEPT
#endif

typedef struct DDUIHangDetector DDUIHangDetector;

typedef int32_t DDUIHangResult;
#define DD_UI_HANG_OK 0
#define DD_UI_HANG_INVALID_ARGUMENT 1
#define DD_UI_HANG_INVALID_STATE 2
#define DD_UI_HANG_BUSY 3
#define DD_UI_HANG_FAILED 4

#define DD_UI_HANG_DETECTED 1
#define DD_UI_HANG_RECOVERED 2

// Timing starts when posting succeeds. A probe still pending at a watchdog
// check after >= 96 ms (32 ms ticks) can establish a hang. The post is not
// proof of when a stall actually started.
// Both phases carry the same detection fields. Unix timestamps are in ns, with
// each endpoint advanced to at least 1 ns after its predecessor if the clock
// stalls or goes backwards. Never subtract them to measure elapsed time.
typedef struct DDUIHangEvent {
  uint32_t size;  // bytes, including this field
  uint32_t phase;
  uint64_t token;  // nonzero, increasing across episodes and detector restarts
  uint32_t uiThreadId;
  uint64_t postedUnixNs;
  uint64_t detectedUnixNs;
  uint64_t elapsedToDetectionNs;  // monotonic, from post to detection commit
  uint64_t initialDurationNs;     // from last below-threshold check, or post

  // Zero at detection. At recovery, durationNs is the monotonic post-to-ack
  // interval, at least elapsedToDetectionNs + 1. The legacy recovery contribution
  // is durationNs - elapsedToDetectionNs, not durationNs - initialDurationNs.
  uint64_t acknowledgedUnixNs;
  uint64_t durationNs;
} DDUIHangEvent;

// Serialized on the watchdog, detection before recovery. The event is borrowed
// only for this call. Keep context valid through stop. Do not throw or make
// lifecycle calls from a callback. No exceptions cross the C boundary.
typedef void(DD_UI_HANG_CALL* DDUIHangCallback)(
    const DDUIHangEvent* event, void* context
);

// Serialize lifecycle calls. Create validates a same-process window and callback
// and tags the window to detect handle reuse. Stop before destroying the window.
// On failure *detector is null if supplied.
DDUIHangResult DD_UI_HANG_CALL DDUIHangCreate(
    HWND window, DDUIHangCallback callback, void* context, DDUIHangDetector** detector
) DD_UI_HANG_NOEXCEPT;

// Stable OS thread ID, available before start for binding the target. Zero for null.
uint32_t DD_UI_HANG_CALL
DDUIHangTargetThreadId(const DDUIHangDetector* detector) DD_UI_HANG_NOEXCEPT;

// Use one copy of this static library per process and one active registration.
// A failed start can be retried. A stopped detector cannot start again.
DDUIHangResult DD_UI_HANG_CALL
DDUIHangStart(DDUIHangDetector* detector) DD_UI_HANG_NOEXCEPT;

// Nonblocking, safe during monitoring and stop. Zero for null or outside the
// interval from detection commit to UI acknowledgement (not callback delivery).
uint64_t DD_UI_HANG_CALL
DDUIHangActiveId(const DDUIHangDetector* detector) DD_UI_HANG_NOEXCEPT;

// Idempotent. Clear the live ID and wait for all callbacks to finish. Drain a
// committed recovery, but never invent one for an unacknowledged hang. Calling
// from the watchdog returns DD_UI_HANG_INVALID_STATE. Retry on cleanup failure.
DDUIHangResult DD_UI_HANG_CALL
DDUIHangStop(DDUIHangDetector* detector) DD_UI_HANG_NOEXCEPT;

// Stop successfully before releasing the handle. Exclude concurrent access.
DDUIHangResult DD_UI_HANG_CALL
DDUIHangDestroy(DDUIHangDetector* detector) DD_UI_HANG_NOEXCEPT;

#ifdef __cplusplus
}
#endif
#undef DD_UI_HANG_NOEXCEPT
