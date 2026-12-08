// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#pragma once

#include <atomic>

#include "OpSysTools.h"
#include "ScopedHandle.h"
#include "pch.h"

// NOTE:
class ThreadInfo {
 public:
  ThreadInfo(uint32_t tid, HANDLE hThread);

  // The sampler never waits for a callback. Keep admission only through the
  // matching ResumeThread, not through sample publication or RUM lookup.
  class StackCaptureScope {
   public:
    explicit StackCaptureScope(ThreadInfo& thread) noexcept;
    ~StackCaptureScope();
    StackCaptureScope(const StackCaptureScope&) = delete;
    StackCaptureScope& operator=(const StackCaptureScope&) = delete;
    explicit operator bool() const noexcept { return _admitted; }

   private:
    ThreadInfo& _thread;
    bool _admitted;
  };

  // The single watchdog closes admission, drains any admitted sampler, and
  // then calls the SDK without holding a mutex. The detector and sampler both
  // own this ThreadInfo through their shared references.
  class HangCallbackScope {
   public:
    explicit HangCallbackScope(ThreadInfo& thread) noexcept;
    ~HangCallbackScope();
    HangCallbackScope(const HangCallbackScope&) = delete;
    HangCallbackScope& operator=(const HangCallbackScope&) = delete;

   private:
    ThreadInfo& _thread;
  };

  uint32_t GetThreadId() const { return _tid; }
  inline HANDLE GetOsThreadHandle() const { return _hThread; }

  inline std::chrono::nanoseconds SetLastWalltimeSampleTimestamp(
      std::chrono::nanoseconds value
  ) {
    auto prevValue = _lastWalltimeSampleTimestamp;
    _lastWalltimeSampleTimestamp = value;
    return prevValue;
  }

  inline std::chrono::milliseconds GetCpuConsumption() const { return _cpuConsumption; }

  inline std::chrono::nanoseconds GetCpuTimestamp() const { return _timestamp; }

  inline std::chrono::milliseconds SetCpuConsumption(
      std::chrono::milliseconds value, std::chrono::nanoseconds timestamp
  ) {
    _timestamp = timestamp;

    auto prevValue = _cpuConsumption;
    _cpuConsumption = value;
    return prevValue;
  }

  inline std::chrono::nanoseconds SetLastWaitSampleTimestamp(
      std::chrono::nanoseconds timestamp
  ) {
    return _lastWaitSampleTimestamp.exchange(timestamp, std::memory_order_relaxed);
  }

  std::chrono::nanoseconds GetLastWaitSampleTimestamp() const {
    return _lastWaitSampleTimestamp.load(std::memory_order_relaxed);
  }

  void ResetWaitIfUnchanged(std::chrono::nanoseconds observed) {
    if (observed != 0ns) {
      _lastWaitSampleTimestamp.compare_exchange_strong(
          observed, 0ns, std::memory_order_relaxed
      );
    }
  }

  std::chrono::nanoseconds ConsumeWaitDuration(
      std::chrono::nanoseconds timestamp, std::chrono::nanoseconds firstWait
  ) {
    auto previous = GetLastWaitSampleTimestamp();
    while (previous < timestamp) {
      if (_lastWaitSampleTimestamp.compare_exchange_weak(
              previous, timestamp, std::memory_order_relaxed
          )) {
        return previous == 0ns ? firstWait : timestamp - previous;
      }
    }
    // The hook already established a newer baseline at recovery.
    return 0ns;
  }

  inline bool IsHangDetected() const { return GetCurrentHangId() != 0; }

  inline uint64_t GetCurrentHangId() const {
    return _currentHangId.load(std::memory_order_acquire);
  }

  inline uint64_t SetCurrentHangId(uint64_t value) {
    return _currentHangId.exchange(value, std::memory_order_acq_rel);
  }

  // Called between profiling sessions, after all sampler/watchdog threads have
  // stopped. ThreadInfo itself is process-scoped, so none of these values may
  // carry over into the next session.
  inline void ResetProfilingState(std::chrono::milliseconds cpuConsumption) {
    _lastWalltimeSampleTimestamp = 0ns;
    _cpuConsumption = cpuConsumption;
    _timestamp = 0ns;
    _lastWaitSampleTimestamp.store(0ns, std::memory_order_relaxed);
    _currentHangId.store(0, std::memory_order_release);
  }

  inline bool GetThreadName(std::string& name) {
    if (_hasThreadName) {
      name = _threadName;
      return true;
    }

    if (OpSysTools::GetNativeThreadName(_hThread, _threadName)) {
      _hasThreadName = true;
      name = _threadName;
      return true;
    }

    return false;
  }

 private:
  friend class UiHangDetectorSessionTests;

  enum CaptureState : unsigned { CaptureActive = 1, CallbackPending = 2 };
  std::atomic<unsigned> _captureState{0};

  // we don't handle the case where a thread ID is reused by the OS after a thread has
  // exited so only keep track of the OS thread ID
  uint32_t _tid;

  ScopedHandle _hThread;

  // will be used for walltime
  std::chrono::nanoseconds _lastWalltimeSampleTimestamp;

  // last CPU consumption in milliseconds
  std::chrono::milliseconds _cpuConsumption;

  // timestamp of the last CPU consumption sample
  std::chrono::nanoseconds _timestamp;

  // keep track of the last time this thread was seen as waiting
  // --> should be reset to 0 when the thread is no more waiting
  //     (i.e. CPU profiler and lock detection part of walltime profiler)
  // since we don't have the start/ end time of the wait, we "jump" from wait to wait
  std::atomic<std::chrono::nanoseconds> _lastWaitSampleTimestamp;

  // set when a UI hang has been detected for this thread and reset once the
  // thread is responsive again
  std::atomic<uint64_t> _currentHangId{0};

  // thread name, if available
  bool _hasThreadName = false;
  std::string _threadName;
};
