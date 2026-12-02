// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include "StackSamplerLoop.h"

#include "CpuTimeProvider.h"
#include "Log.h"
#include "OpSysTools.h"
#include "OsSpecificApi.h"
#include "pch.h"

constexpr const wchar_t* ThreadName = L"DD_StackSampler";

StackSamplerLoop::StackSamplerLoop(
    Configuration* pConfiguration,
    ThreadList* pThreadList,
    CpuTimeProvider* pCpuTimeProvider,
    WallTimeProvider* pWallTimeProvider,
    IRumViewContextProvider* pRumViewContextProvider,
    IViewVitalsAccumulator* pViewVitalsAccumulator
)
    : _samplingPeriod(pConfiguration->CpuWallTimeSamplingPeriod()),
      _cpuThreadsThreshold(pConfiguration->CpuThreadsThreshold()),
      _walltimeThreadsThreshold(pConfiguration->WalltimeThreadsThreshold()),
      _stopEvent(::CreateEventW(nullptr, TRUE, FALSE, nullptr)),
      _stopRequested(false),
      _pThreadList(pThreadList),
      _pCpuTimeProvider(pCpuTimeProvider),
      _pWallTimeProvider(pWallTimeProvider),
      _pRumViewContextProvider(pRumViewContextProvider),
      _pViewVitalsAccumulator(pViewVitalsAccumulator),
      _iteratorCpuTime(0),
      _iteratorWallTime(0),
      _pLoopThread(nullptr) {
  _iteratorCpuTime = _pThreadList->CreateIterator();
  _iteratorWallTime = _pThreadList->CreateIterator();
  _nbCores = OsSpecificApi::GetProcessorCount();

  // deal with configuration
  if (!pConfiguration->IsCpuProfilingEnabled()) {
    _pCpuTimeProvider = nullptr;
  }
  if (!pConfiguration->IsWallTimeProfilingEnabled()) {
    _pWallTimeProvider = nullptr;
  }
}

StackSamplerLoop::~StackSamplerLoop() { Stop(); }

bool StackSamplerLoop::Start() {
  std::lock_guard<std::mutex> lifecycleLock(_lifecycleMutex);

  // avoid consuming resources if neither cpu nor walltime profiling is enabled
  if ((_pCpuTimeProvider == nullptr) && (_pWallTimeProvider == nullptr)) {
    return true;
  }

  if (_pLoopThread != nullptr) {
    Log::Warn("StackSamplerLoop is already running.");
    return true;
  }

  if (_hasStarted || IsStopRequested()) {
    Log::Warn("StackSamplerLoop cannot be restarted: create a new instance.");
    return false;
  }

  if (!_stopEvent.IsValid()) {
    Log::Error("Failed to create the StackSamplerLoop stop event.");
    return false;
  }

  _hasStarted = true;
  _pLoopThread = std::make_unique<std::thread>([this] {
    OpSysTools::SetNativeThreadName(ThreadName);
    MainLoop();
  });
  return true;
}

void StackSamplerLoop::Stop() {
  std::lock_guard<std::mutex> lifecycleLock(_lifecycleMutex);

  _stopRequested.store(true, std::memory_order_release);
  if (_stopEvent.IsValid()) {
    ::SetEvent(_stopEvent);
  }

  if (_pLoopThread != nullptr) {
    try {
      _pLoopThread->join();
      _pLoopThread.reset();
    } catch (const std::exception& e) {
      Log::Error("Failed to join the StackSamplerLoop thread: ", e.what());
    }
  }
}

bool StackSamplerLoop::IsStopRequested() const {
  return _stopRequested.load(std::memory_order_acquire);
}

void StackSamplerLoop::MainLoop() {
  DWORD samplingPeriodMs = static_cast<DWORD>(_samplingPeriod.count() / 1000000);
  for (;;) {
    // same timeout as a ::Sleep() to keep the sampling cadence, but Stop() ends
    // the wait immediately
    if (samplingPeriodMs == 0) {
      // A zero-timeout wait only polls; preserve the previous scheduler yield.
      ::Sleep(0);
    }
    DWORD waitResult = ::WaitForSingleObject(_stopEvent, samplingPeriodMs);
    if (waitResult != WAIT_TIMEOUT) {
      if (waitResult == WAIT_FAILED) {
        Log::Error(
            "StackSamplerLoop failed to wait for its stop event. Error code: ",
            ::GetLastError()
        );
      }
      break;
    }

    try {
      MainLoopIteration();
    } catch (...) {
      Log::Error("Unknown Exception in StackSamplerLoop::MainLoop.");
    }
  }
}

void StackSamplerLoop::MainLoopIteration() {
  if (_pCpuTimeProvider != nullptr) {
    CpuProfilingIteration();
  }

  if ((_pWallTimeProvider != nullptr) && !IsStopRequested()) {
    WalltimeProfilingIteration();
  }
}

void StackSamplerLoop::CpuProfilingIteration() {
  uint32_t sampledThreads = 0;
  uint32_t managedThreadsCount = static_cast<uint32_t>(_pThreadList->Count());
  uint32_t sampledThreadsCount = (std::min)(managedThreadsCount, _cpuThreadsThreshold);
  std::shared_ptr<ThreadInfo> pThreadInfo = nullptr;

  for (uint32_t i = 0; i < sampledThreadsCount && !IsStopRequested(); i++) {
    pThreadInfo = _pThreadList->LoopNext(_iteratorCpuTime);
    if (pThreadInfo != nullptr) {
      // don't sample the sampling thread
      if (pThreadInfo->GetThreadId() == ::GetCurrentThreadId()) {
        pThreadInfo.reset();
        continue;
      }

      // sample only if the thread is currently running on a core
      auto lastConsumption = pThreadInfo->GetCpuConsumption();
      auto [isRunning, currentConsumption, failure] =
          OsSpecificApi::IsRunning(pThreadInfo->GetOsThreadHandle());

      // Note: it is not possible to get this information on Windows 32-bit or in some
      // cases in 64-bit
      //       so isRunning should be true if this thread consumed some CPU since the
      //       last iteration
      if (failure) {
        isRunning = (lastConsumption < currentConsumption);
      }

      if (isRunning) {
        // if it was waiting, reset the waiting timestamp
        // TODO: not sure if a wait sample should be generated in case it was waiting
        // when we detect that it is now running...
        //       maybe the cpu iteration should happen before the walltime iteration?
        pThreadInfo->SetLastWaitSampleTimestamp(0ns);

        auto cpuDelta = currentConsumption - lastConsumption;

        // we don't collect a sample for this thread is no CPU was consumed since the
        // last check
        if (cpuDelta > 0ms) {
          auto lastCpuTimestamp = pThreadInfo->GetCpuTimestamp();
          auto thisSampleTimestamp = OpSysTools::GetHighPrecisionTimestamp();

          // Work in nanoseconds to avoid precision loss when capping.
          std::chrono::nanoseconds cpuForSample = cpuDelta;

          // For the first computation, no need to deal with overlapping CPU usage
          if (lastCpuTimestamp != 0ns) {
            // detect overlapping CPU usage
            auto threshold = lastCpuTimestamp + cpuForSample;
            if (threshold > thisSampleTimestamp) {
              // Cap to elapsed wall-clock time to avoid over-counting.
              // Subtract 1µs safety margin to avoid attributing 100% CPU.
              auto elapsed = thisSampleTimestamp - lastCpuTimestamp;
              cpuForSample = elapsed > 1us ? elapsed - 1us : 0ns;
            }
          }

          pThreadInfo->SetCpuConsumption(currentConsumption, thisSampleTimestamp);

          CollectOneThreadSample(
              pThreadInfo,
              thisSampleTimestamp,
              cpuForSample,
              PROFILING_TYPE::CpuTime,
              WAIT_REASON_NONE
          );

          // don't scan more threads than nb logical cores
          sampledThreads++;
          if (sampledThreads >= _nbCores) {
            break;
          }
        }
      }
      pThreadInfo.reset();
    }
  }
}

void StackSamplerLoop::WalltimeProfilingIteration() {
  uint32_t managedThreadsCount = static_cast<uint32_t>(_pThreadList->Count());
  uint32_t sampledThreadsCount =
      (std::min)(managedThreadsCount, _walltimeThreadsThreshold);

  uint32_t i = 0;

  ThreadInfo* firstThread = nullptr;
  std::shared_ptr<ThreadInfo> pThreadInfo = nullptr;

  do {
    if (IsStopRequested()) {
      break;
    }

    pThreadInfo = _pThreadList->LoopNext(_iteratorWallTime);

    // either the list is empty or iterator is not in the array range
    // so prefer bailing out
    if (pThreadInfo == nullptr) {
      break;
    }

    // don't sample the sampling thread
    DWORD threadId = pThreadInfo->GetThreadId();
    if (pThreadInfo->GetThreadId() == ::GetCurrentThreadId()) {
      pThreadInfo.reset();
      continue;
    }

    if (firstThread == pThreadInfo.get()) {
      pThreadInfo.reset();
      break;
    }

    if (firstThread == nullptr) {
      firstThread = pThreadInfo.get();
    }

    auto thisSampleTimestamp = OpSysTools::GetHighPrecisionTimestamp();
    auto prevSampleTimestamp =
        pThreadInfo->SetLastWalltimeSampleTimestamp(thisSampleTimestamp);
    auto duration = ComputeWallTime(thisSampleTimestamp, prevSampleTimestamp);

    // check if the thread is waiting and for which reason
    auto [isWaiting, waitReason, failure] =
        OsSpecificApi::IsWaiting(pThreadInfo->GetOsThreadHandle());
    if (failure || !isWaiting || pThreadInfo->IsHangDetected()) {
      //                                      ^-- during a hang, we don't want to emit
      // wait sample to avoid double counting the wait time (the hang is already counted
      // as wait time) but still emit a walltime sample
      waitReason = WAIT_REASON_NONE;
    }

    // get callstack and create sample
    CollectOneThreadSample(
        pThreadInfo, thisSampleTimestamp, duration, PROFILING_TYPE::WallTime, waitReason
    );

    pThreadInfo.reset();
    i++;

  } while (i < sampledThreadsCount);
}

void StackSamplerLoop::CollectOneThreadSample(
    std::shared_ptr<ThreadInfo>& pThreadInfo,
    std::chrono::nanoseconds thisSampleTimestamp,
    std::chrono::nanoseconds duration,
    PROFILING_TYPE profilingType,
    ULONG waitingReason
) {
  StackFrameCollector::CheckLoaderFlags();

  // Suspend the thread AND grab its CONTEXT in one shot. The CONTEXT acts both
  // as the suspend-fence (per Raymond Chen) and as the unwind seed below, so we
  // pay for a single GetThreadContext per sample instead of two.
  // The CONTEXT is ~1.2 KB on x64; we keep a single instance on the stack and
  // let CaptureStack mutate it in place (RtlVirtualUnwind rewrites the
  // register state frame-by-frame) instead of copying it.
  CONTEXT seedContext;
  if (!_stackFrameCollector.TrySuspendThread(pThreadInfo, seedContext)) {
    return;
  }

  bool isTruncated = false;
  uint64_t frames[MaxFrameCount];
  uint16_t framesCount = MaxFrameCount;
  bool isStackCaptured = (_stackFrameCollector.CaptureStack(
      pThreadInfo->GetOsThreadHandle(), seedContext, frames, framesCount, isTruncated
  ));
  // resume the thread before doing any allocation that could cause a deadlock
  ::ResumeThread(pThreadInfo->GetOsThreadHandle());

  if (isStackCaptured) {
    // set a null address for the last frame in case of truncated stack
    if (isTruncated) {
      frames[framesCount - 1] = 0;
    }

    // Snapshot the current RUM view context (shared-lock, fast copy)
    RumViewContext rumView;
    bool hasRumView = false;
    if (_pRumViewContextProvider != nullptr) {
      hasRumView = _pRumViewContextProvider->GetCurrentViewContext(rumView);
    }

    // create a sample
    if (profilingType == PROFILING_TYPE::CpuTime) {
      Sample sample = Sample(thisSampleTimestamp, pThreadInfo, frames, framesCount);
      if (hasRumView) {
        sample.SetRumViewContext(std::move(rumView));
      }
      _pCpuTimeProvider->Add(std::move(sample), duration);

      if (hasRumView && _pViewVitalsAccumulator != nullptr) {
        _pViewVitalsAccumulator->AccumulateViewVitals(
            ViewVitalKind::CpuTime, duration.count()
        );
      }
    } else if (profilingType == PROFILING_TYPE::WallTime) {
      std::chrono::nanoseconds waitDuration = 0ns;

      // check if the thread is waiting
      if (waitingReason != WAIT_REASON_NONE) {
        // compute the "current" wait duration
        // since we don't have the start/ end time of the wait, we "jump" from wait to
        // wait
        auto lastWaitTimestamp =
            pThreadInfo->SetLastWaitSampleTimestamp(thisSampleTimestamp);
        if (lastWaitTimestamp != 0ns) {
          waitDuration = thisSampleTimestamp - lastWaitTimestamp;
        } else {
          waitDuration = _samplingPeriod;  // at least one sampling period has elapsed
                                           // since the last wait sample
        }
      }

      Sample sample = Sample(thisSampleTimestamp, pThreadInfo, frames, framesCount);
      if (hasRumView) {
        sample.SetRumViewContext(std::move(rumView));
      }
      _pWallTimeProvider->Add(std::move(sample), duration, waitDuration, waitingReason);

      if (hasRumView && _pViewVitalsAccumulator != nullptr) {
        _pViewVitalsAccumulator->AccumulateViewVitals(
            ViewVitalKind::WaitTime, waitDuration.count()
        );
      }
    } else {
      // should neven happen
    }
  }
}

std::chrono::nanoseconds StackSamplerLoop::ComputeWallTime(
    std::chrono::nanoseconds currentTimestampNs,
    std::chrono::nanoseconds prevTimestampNs
) {
  if (prevTimestampNs == 0ns) {
    // prevTimestampNs = 0 means that it is the first time the wall time is computed for
    // a given thread
    // --> at least one sampling period has elapsed
    return _samplingPeriod;
  }

  if (prevTimestampNs > 0ns) {
    auto durationNs = currentTimestampNs - prevTimestampNs;
    return (std::max)(0ns, durationNs);
  } else {
    // this should never happen
    // count at least one sampling period
    return _samplingPeriod;
  }
}
