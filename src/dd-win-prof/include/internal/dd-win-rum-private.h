// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "dd-win-prof.h"
#include "error.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ProfilingData {
  // Size of this append-only structure. Future fields must be appended after reserved.
  uint32_t struct_size;
  // Zero on success. Nonzero values are opaque errors with null pprof bytes;
  // pass them to GetProfilingErrorMessage for static descriptive text.
  uint32_t result;
  // Zstd-compressed pprof. Older profiler versions emitted LZ4.
  // Consumers supporting both versions must detect compression from the frame bytes.
  // Immutable library-owned bytes, valid only during the synchronous callback.
  const uint8_t* pprof_bytes;
  size_t pprof_size;
  // Wall-clock milliseconds since Unix epoch, not monotonic timestamps.
  int64_t start_unix_time_ms;
  int64_t end_unix_time_ms;
  // True for the final export from an explicit StopProfiler(), including errors.
  uint8_t is_last;
  // Zero-filled tail reserved for alignment. Do not repurpose these bytes.
  uint8_t reserved[7];
} ProfilingData;

// Periodic calls run on the exporter thread; final export runs on the stopping thread.
// SDK callbacks must return promptly and must not throw across this C boundary.
// Do not wait on the monitored UI thread or on work that could be blocked in a
// lifecycle call. Direct lifecycle and registration calls from either
// SDK callback fail without effect; StopProfiler returns without stopping.
// Preparation errors can follow a delivered profile. Failed deliveries are not retried.
// Errors do not stop profiling.
typedef void(DD_WIN_PROF_CALL* ProfilingDataCallback)(
    const ProfilingData* data, void* user_data
);

typedef struct _RumSessionContext {
  const char* application_id;  // UUID string, set once per process lifetime
  const char* session_id;      // UUID string, changes on session rotation
} RumSessionContext;

typedef struct _RumViewValues {
  const char* view_id;    // UUID string; NULL or "" to clear current view
  const char* view_name;  // human-readable name, e.g. "HomePage"
} RumViewValues;

// Register while stopped: waits for an in-progress start or stop, and fails while the
// profiler runs or from an SDK callback. A non-null callback may use
// a null context. (NULL, NULL) unregisters and restores HTTP delivery; (NULL, non-NULL)
// is rejected without changing the current registration.
// Registration survives setup and stop/start. Failure preserves the previous callback.
// Register before setup to omit HTTP credentials in noEnvVars mode; StartProfiler()
// rejects such a setup if the callback is unregistered before it starts.
// Callback mode discards RUM records; per-sample labels remain in pprof.
// The profiler never owns user_data. Safe teardown is StopProfiler(), unregister, then
// destroy user_data. Retaining callers must copy pprof_bytes before returning.
DD_WIN_PROF_API bool DD_WIN_PROF_CALL
SetupProfilingDataCallback(ProfilingDataCallback callback, void* user_data);

enum {
  WINDOWS_UI_HANG_STARTED = 1,
  WINDOWS_UI_HANG_ENDED = 2,
};

// Called synchronously and serially on the watchdog thread. The watchdog has
// released any suspension it took for stack capture, but the regular sampler
// can still suspend the monitored UI thread or other application threads.
// Return promptly without blocking, acquiring locks, allocating, or waiting or
// spinning for another thread. For example, make a bounded attempt to publish
// the event to a preallocated, non-blocking queue, then return even if it is full.
// Do not throw or call lifecycle or registration APIs from this callback.
//
// - STARTED is emitted when a UI hang crosses the detection threshold.
// - ENDED is emitted when the UI thread acknowledges the watchdog's probe.
// Both carry the same numeric hang ID as the corresponding pprof samples.
// Stopping while a hang is active does not emit a synthetic ENDED event.
typedef void(DD_WIN_PROF_CALL* WindowsUIHangCallback)(
    uint64_t hang_id, uint32_t event, void* user_data
);

// Call after successful StartProfiler and before successful MonitorWindowHangs.
// A non-null callback may use null user_data. To replace a callback, first unregister
// it with (NULL, NULL), which succeeds even when no callback was registered.
// Failed monitoring leaves registration editable. Once monitoring starts successfully,
// both registration and unregistration fail, even if no callback was registered.
// The profiler never owns user_data. It is safe to free after successful unregister
// or after explicit StopProfiler returns outside an SDK callback. Stop waits for
// any picked-up notification to finish. A new session starts without a callback.
DD_WIN_PROF_API bool DD_WIN_PROF_CALL
RegisterWindowsUIHangCallback(WindowsUIHangCallback callback, void* user_data);

// Set stable RUM session context. Safe to call from any thread.
// application_id: write-once per process. First non-empty value is stored
// as a profile-level tag; subsequent calls with a different value return false.
// session_id: updated on every call. Session transitions are tracked with
// timestamps.
// Pass NULL to end the current session: completes any pending session
// and view records, then returns true.
// Returns false if application_id or session_id is missing/empty,
// or a different application_id is rejected.
DD_WIN_PROF_API bool SetRumSession(const RumSessionContext* pContext);

// Set volatile RUM view context with explicit view_id. Safe to call from any thread.
// Pass NULL/empty view_id to clear the current view (signals "between views").
// Returns false if no session is active.
DD_WIN_PROF_API bool SetRumView(const RumViewValues* pContext);

#ifdef __cplusplus
}
#endif
