// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#pragma once

#include <atomic>
#include <mutex>
#include <tuple>

#include "Configuration.h"
#include "CpuTimeProvider.h"
#include "ProfilingConstants.h"
#include "ScopedHandle.h"
#include "StackFrameCollector.h"
#include "ThreadList.h"
#include "WalltimeProvider.h"
#include "pch.h"

typedef enum { WallTime, CpuTime } PROFILING_TYPE;

const ULONG WAIT_REASON_NONE = 0xFFFF;

// The sampler loop as seen by ProfilingSession. Tests provide their own implementation.
class IStackSamplerLoop {
 public:
  virtual ~IStackSamplerLoop() = default;

  virtual bool Start() = 0;
  virtual void Stop() = 0;
};

class StackSamplerLoop : public IStackSamplerLoop {
 public:
  StackSamplerLoop(
      Configuration* pConfiguration,
      ThreadList* pThreadList,
      CpuTimeProvider* pCpuTimeProvider,
      WallTimeProvider* pWallTimeProvider
  );
  ~StackSamplerLoop() override;

  // One instance runs at most once: each profiling session creates its own loop.
  // Start() is ignored while running and after Stop(). Stop() may be called any
  // number of times, before Start(), while running, and from the destructor.
  //
  // Start() returns false when the loop cannot run: after Stop(), or without a stop
  // event. It returns true when the loop runs, including when it was already running,
  // and when neither CPU nor walltime profiling is enabled, since nothing has to be
  // sampled. It throws like the std::thread constructor when the thread cannot be
  // created.
  bool Start() override;
  void Stop() override;

 private:
  friend class StackSamplerLoopTests;

  bool IsStopRequested() const;
  void MainLoop();
  void MainLoopIteration();
  void CpuProfilingIteration();
  void WalltimeProfilingIteration();
  bool CollectCpuTimeSample(
      std::shared_ptr<ThreadInfo>& pThreadInfo,
      std::tuple<bool, std::chrono::milliseconds, bool> cpuQuery
  );
  void CollectWallTimeSample(
      std::shared_ptr<ThreadInfo>& pThreadInfo,
      std::chrono::nanoseconds timestamp,
      std::chrono::nanoseconds duration,
      std::tuple<bool, ULONG, bool> waitQuery
  );
  void CollectOneThreadSample(
      std::shared_ptr<ThreadInfo>& pThreadInfo,
      std::chrono::nanoseconds thisSampleTimestamp,
      std::chrono::nanoseconds duration,
      PROFILING_TYPE profilingType,
      ULONG waitingReason,
      uint64_t hangId
  );  // waitingReason is only used for WallTime samples
  std::chrono::nanoseconds ComputeWallTime(
      std::chrono::nanoseconds currentTimestampNs,
      std::chrono::nanoseconds prevTimestampNs
  );

 private:
  static const int MaxFrameCount = dd_win_prof::kMaxStackDepth;

  // serializes Start() and Stop()
  std::mutex _lifecycleMutex;
  std::unique_ptr<std::thread> _pLoopThread;
  bool _hasStarted = false;

  // Manual-reset and never reset: once Stop() sets it, every wait returns
  // immediately, so a stop cannot be missed whatever the loop is doing.
  ScopedHandle _stopEvent;
  // lets an ongoing iteration give up without a system call
  std::atomic<bool> _stopRequested;

  // configuration
  std::chrono::nanoseconds _samplingPeriod;
  uint32_t _cpuThreadsThreshold;
  uint32_t _walltimeThreadsThreshold;

  uint32_t _nbCores;

  ThreadList* _pThreadList;
  uint32_t _iteratorCpuTime;
  uint32_t _iteratorWallTime;

  StackFrameCollector _stackFrameCollector;
  CpuTimeProvider* _pCpuTimeProvider;
  WallTimeProvider* _pWallTimeProvider;
};
