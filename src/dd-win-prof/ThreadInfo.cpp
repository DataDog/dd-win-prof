// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include "ThreadInfo.h"

#include <cassert>

#include "pch.h"

ThreadInfo::ThreadInfo(uint32_t tid, HANDLE hThread)
    : _tid(tid),
      _hThread(ScopedHandle(hThread)),
      _lastWalltimeSampleTimestamp{0ns},
      _lastWaitSampleTimestamp{0ns},  // the first time a thread is seen as waiting, the
                                      // sampling period is accounted as wait time
      _cpuConsumption{0ms},
      _timestamp{0ns} {}

ThreadInfo::StackCaptureScope::StackCaptureScope(ThreadInfo& thread) noexcept
    : _thread(thread) {
  unsigned idle = 0;
  _admitted = _thread._captureState.compare_exchange_strong(
      idle, CaptureActive, std::memory_order_acquire, std::memory_order_relaxed
  );
}

ThreadInfo::StackCaptureScope::~StackCaptureScope() {
  if (_admitted &&
      (_thread._captureState.fetch_and(~CaptureActive, std::memory_order_release) &
       CallbackPending)) {
    _thread._captureState.notify_one();
  }
}

ThreadInfo::HangCallbackScope::HangCallbackScope(ThreadInfo& thread) noexcept
    : _thread(thread) {
  const auto state =
      _thread._captureState.fetch_or(CallbackPending, std::memory_order_acq_rel);
  assert((state & CallbackPending) == 0);
  if (state & CaptureActive) {
    _thread._captureState.wait(
        CaptureActive | CallbackPending, std::memory_order_acquire
    );
  }
}

ThreadInfo::HangCallbackScope::~HangCallbackScope() {
  _thread._captureState.store(0, std::memory_order_release);
}
