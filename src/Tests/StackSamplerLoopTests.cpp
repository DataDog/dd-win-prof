// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>
#include <thread>

#include "../dd-win-prof/CpuTimeProvider.h"
#include "../dd-win-prof/EnvironmentVariables.h"
#include "../dd-win-prof/OsSpecificApi.h"
#include "../dd-win-prof/StackSamplerLoop.h"
#include "LocalHttpServer.h"
#include "pch.h"

using namespace std::chrono_literals;

// Bounds waits for events expected almost immediately. It is far shorter than
// the sampling period used to prove that Stop() does not wait for the next
// iteration.
constexpr auto kTimeout = 10s;
// Must exceed every in-test wait, so that a slow wait fails its test instead of
// killing the process.
constexpr auto kProcessDeadline = 60s;
constexpr auto kFastPeriod = 1ms;
constexpr auto kNeverElapsingPeriod = 1h;
// KWAIT_REASON::UserRequest: reported for WaitForSingleObject, not for Sleep
constexpr ULONG kUserRequestWaitReason = 6;

// A cancellation regression must fail the process instead of hanging while a
// blocked thread is joined.
class ProcessDeadline {
 public:
  ProcessDeadline(const char* operation, std::chrono::milliseconds timeout)
      : _completed(::CreateEventW(nullptr, TRUE, FALSE, nullptr)),
        _operation(operation) {
    if (_completed.IsValid()) {
      DWORD timeoutMs = static_cast<DWORD>(timeout.count());
      _watchdog = std::thread([this, timeoutMs] {
        if (::WaitForSingleObject(_completed, timeoutMs) == WAIT_TIMEOUT) {
          std::fprintf(stderr, "%s exceeded the process deadline\n", _operation);
          std::fflush(stderr);
          ::TerminateProcess(::GetCurrentProcess(), ERROR_TIMEOUT);
          std::abort();
        }
      });
    }
  }

  ~ProcessDeadline() {
    if (_completed.IsValid()) {
      ::SetEvent(_completed);
    }
    if (_watchdog.joinable()) {
      _watchdog.join();
    }
  }

  bool IsValid() { return _completed.IsValid(); }

 private:
  ScopedHandle _completed;
  const char* _operation;
  std::thread _watchdog;
};

class StackSamplerLoopTests : public ::testing::Test {
 protected:
  void SetUp() override {
    // armed until the end of TearDown() so that it also covers loop destruction
    _deadline.emplace(
        ::testing::UnitTest::GetInstance()->current_test_info()->name(),
        kProcessDeadline
    );
    ASSERT_TRUE(_deadline->IsValid());

    // Direct sampler calls require enabled providers regardless of the environment.
    _configuration.ResetToDefaults();
    _previousValuesCount = Sample::ValuesCount;
    Sample::SetValuesCount(_registry.GetValueTypes().size());

    // a parked thread gives the walltime sampler something to sample
    _releaseEvent = ScopedHandle(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ASSERT_TRUE(_releaseEvent.IsValid());
    _sampledThread =
        std::thread([this] { ::WaitForSingleObject(_releaseEvent, INFINITE); });
    HANDLE hThread = nullptr;
    ASSERT_TRUE(
        ::DuplicateHandle(
            ::GetCurrentProcess(),
            _sampledThread.native_handle(),
            ::GetCurrentProcess(),
            &hThread,
            0,
            FALSE,
            DUPLICATE_SAME_ACCESS
        )
    );
    _sampledThreadId = ::GetThreadId(hThread);
    _threadList.AddThread(_sampledThreadId, hThread);
  }

  void TearDown() override {
    if (_releaseEvent.IsValid()) {
      ::SetEvent(_releaseEvent);
    }
    if (_sampledThread.joinable()) {
      _sampledThread.join();
    }
    Sample::SetValuesCount(_previousValuesCount);
    _deadline.reset();
  }

  std::unique_ptr<StackSamplerLoop> CreateLoop(std::chrono::nanoseconds period) {
    _configuration.SetCpuWallTimeSamplingPeriod(period);
    return std::make_unique<StackSamplerLoop>(
        &_configuration, &_threadList, nullptr, &_wallTimeProvider
    );
  }

  static Configuration ConfigWithoutWallTime(bool cpuEnabled) {
    ScopedEnvironment cpu(
        EnvironmentVariables::CpuProfilingEnabled, cpuEnabled ? "1" : "0"
    );
    ScopedEnvironment wall(EnvironmentVariables::WallTimeProfilingEnabled, "0");
    return Configuration();
  }

  static bool IsRunning(StackSamplerLoop& loop) {
    std::lock_guard<std::mutex> lock(loop._lifecycleMutex);
    return loop._pLoopThread != nullptr;
  }

  // Runs one iteration on the calling thread, without any loop thread.
  static void RunIteration(StackSamplerLoop& loop) { loop.MainLoopIteration(); }
  static void RunWalltimeIteration(StackSamplerLoop& loop) {
    loop.WalltimeProfilingIteration();
  }
  static bool CollectCpu(
      StackSamplerLoop& loop,
      std::shared_ptr<ThreadInfo>& thread,
      std::tuple<bool, std::chrono::milliseconds, bool> cpuQuery
  ) {
    return loop.CollectCpuTimeSample(thread, cpuQuery);
  }
  static void CollectWall(
      StackSamplerLoop& loop,
      std::shared_ptr<ThreadInfo>& thread,
      std::chrono::nanoseconds timestamp,
      std::chrono::nanoseconds duration,
      std::tuple<bool, ULONG, bool> waitQuery
  ) {
    loop.CollectWallTimeSample(thread, timestamp, duration, waitQuery);
  }
  static void CollectSample(
      StackSamplerLoop& loop,
      std::shared_ptr<ThreadInfo> thread,
      std::chrono::nanoseconds timestamp,
      std::chrono::nanoseconds duration,
      PROFILING_TYPE profilingType,
      ULONG waitingReason,
      uint64_t hangId
  ) {
    loop.CollectOneThreadSample(
        thread, timestamp, duration, profilingType, waitingReason, hangId
    );
  }

  // Simulates a Stop() committed while an iteration is about to run.
  static void RequestStop(StackSamplerLoop& loop) {
    loop._stopRequested.store(true, std::memory_order_release);
  }

  // The returned handle stays usable after the loop object is gone, to check
  // that its thread has exited.
  static ScopedHandle DuplicateLoopThreadHandle(StackSamplerLoop& loop) {
    std::lock_guard<std::mutex> lock(loop._lifecycleMutex);
    if (loop._pLoopThread == nullptr) {
      return ScopedHandle(nullptr);
    }
    HANDLE hThread = nullptr;
    if (!::DuplicateHandle(
            ::GetCurrentProcess(),
            loop._pLoopThread->native_handle(),
            ::GetCurrentProcess(),
            &hThread,
            0,
            FALSE,
            DUPLICATE_SAME_ACCESS
        )) {
      return ScopedHandle(nullptr);
    }
    return ScopedHandle(hThread);
  }

  template <typename Predicate>
  static bool WaitUntil(Predicate predicate) {
    auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (!predicate()) {
      if (std::chrono::steady_clock::now() > deadline) {
        return false;
      }
      std::this_thread::sleep_for(1ms);
    }
    return true;
  }

  static bool WaitForThreadToBlockOnObject(HANDLE hThread) {
    return WaitUntil([hThread] {
      auto [isWaiting, waitReason, failure] = OsSpecificApi::IsWaiting(hThread);
      return !failure && isWaiting && (waitReason == kUserRequestWaitReason);
    });
  }

  size_t DrainSamples() {
    std::vector<Sample> samples;
    return _wallTimeProvider.MoveSamples(samples);
  }

  bool WaitForSamples() {
    return WaitUntil([this] { return DrainSamples() > 0; });
  }

  std::optional<ProcessDeadline> _deadline;
  SampleValueTypeProvider _registry;
  WallTimeProvider _wallTimeProvider{_registry};
  Configuration _configuration;
  ThreadList _threadList;
  size_t _previousValuesCount = 0;
  ScopedHandle _releaseEvent{nullptr};
  DWORD _sampledThreadId = 0;
  std::thread _sampledThread;
};

TEST_F(StackSamplerLoopTests, NewLoopSamplesAfterPreviousLoopIsDestroyed) {
  auto loop = CreateLoop(kFastPeriod);

  loop->Start();
  ASSERT_TRUE(WaitForSamples()) << "first loop did not sample";
  loop.reset();

  // the loop thread is joined, so nothing can be added after this drain
  DrainSamples();
  EXPECT_EQ(DrainSamples(), 0u);

  // ThreadInfo baselines and iterators are reset before each session's loop is
  // created, as ProfilingSession::Start does
  _threadList.ResetProfilingState();
  loop = CreateLoop(kFastPeriod);
  loop->Start();
  EXPECT_TRUE(IsRunning(*loop));
  ASSERT_TRUE(WaitForSamples()) << "second loop did not sample";
  loop->Stop();
  EXPECT_FALSE(IsRunning(*loop));
}

TEST_F(
    StackSamplerLoopTests, RecoveryBetweenTimestampAndHangSnapshotPreservesWaitBaseline
) {
  StackSamplerLoop loop(&_configuration, &_threadList, nullptr, &_wallTimeProvider);
  auto thread = _threadList.GetThread(_sampledThreadId);
  ASSERT_NE(thread, nullptr);
  // Avoid capturing the worker's Windows startup stack before it reaches its wait.
  ASSERT_TRUE(WaitForThreadToBlockOnObject(thread->GetOsThreadHandle()))
      << "sampled worker never reached its wait";
  thread->SetCurrentHangId(7);
  thread->ConsumeWaitDuration(10ns, 5ns);
  const auto wallTimestamp = 20ns;
  // The hook acknowledges the probe before the sampler snapshots the live ID.
  thread->SetCurrentHangId(0);
  CollectWall(loop, thread, wallTimestamp, 10ns, {true, kUserRequestWaitReason, false});
  EXPECT_EQ(thread->GetLastWaitSampleTimestamp(), wallTimestamp);
  CollectWall(loop, thread, 35ns, 15ns, {true, kUserRequestWaitReason, false});
  std::vector<Sample> samples;
  ASSERT_EQ(_wallTimeProvider.MoveSamples(samples), 2u);
  auto offset = _wallTimeProvider.GetValueOffsets()[1];
  EXPECT_EQ(samples[0].GetHangId(), 0u);
  EXPECT_EQ(samples[0].GetValues()[offset], 10);
  EXPECT_EQ(samples[1].GetValues()[offset], 15);
}

TEST_F(StackSamplerLoopTests, StaleObservationsDoNotOverwriteNewerWaitBaseline) {
  auto thread = _threadList.GetThread(_sampledThreadId);
  ASSERT_NE(thread, nullptr);
  EXPECT_EQ(thread->ConsumeWaitDuration(0ns, 10ns), 0ns);
  EXPECT_EQ(thread->ConsumeWaitDuration(10ns, 10ns), 10ns);
  EXPECT_EQ(thread->ConsumeWaitDuration(30ns, 10ns), 20ns);
  EXPECT_EQ(thread->ConsumeWaitDuration(30ns, 10ns), 0ns);
  EXPECT_EQ(thread->ConsumeWaitDuration(20ns, 10ns), 0ns);
  EXPECT_EQ(thread->GetLastWaitSampleTimestamp(), 30ns);
  EXPECT_EQ(thread->ConsumeWaitDuration(35ns, 10ns), 5ns);
  thread->ResetWait();
  EXPECT_EQ(thread->ConsumeWaitDuration(80ns, 10ns), 10ns);
}

TEST_F(StackSamplerLoopTests, OnlyKnownNonWaitBreaksWallOnlyWaitContinuity) {
  auto thread = _threadList.GetThread(_sampledThreadId);
  ASSERT_NE(thread, nullptr);
  ASSERT_TRUE(WaitForThreadToBlockOnObject(thread->GetOsThreadHandle()));
  auto loop = CreateLoop(10ms);
  const auto waitOffset = _wallTimeProvider.GetValueOffsets()[1];

  auto replay = [&](std::optional<std::tuple<bool, ULONG, bool>> middle,
                    std::chrono::nanoseconds expectedWait) {
    thread->ResetWait();
    CollectWall(*loop, thread, 10ms, 10ms, {true, kUserRequestWaitReason, false});
    if (middle) {
      CollectWall(*loop, thread, 20ms, 10ms, *middle);
    }
    CollectWall(
        *loop, thread, 30ms, middle ? 10ms : 20ms, {true, kUserRequestWaitReason, false}
    );

    std::vector<Sample> samples;
    ASSERT_EQ(_wallTimeProvider.MoveSamples(samples), middle ? 3u : 2u);
    EXPECT_EQ(
        samples.front().GetValues()[waitOffset], std::chrono::nanoseconds(10ms).count()
    );
    if (middle) {
      EXPECT_EQ(samples[1].GetValues()[waitOffset], 0);
    }
    EXPECT_EQ(samples.back().GetValues()[waitOffset], expectedWait.count());
  };

  replay(std::make_tuple(false, kUserRequestWaitReason, false), 10ms);
  replay(std::make_tuple(false, WAIT_REASON_NONE, true), 20ms);
  replay(std::nullopt, 20ms);
}

TEST_F(StackSamplerLoopTests, CpuRunningAloneBreaksWallWaitContinuity) {
  CpuTimeProvider cpu(_registry);
  Sample::SetValuesCount(_registry.GetValueTypes().size());
  _configuration.SetCpuWallTimeSamplingPeriod(10ms);
  StackSamplerLoop loop(&_configuration, &_threadList, &cpu, &_wallTimeProvider);
  auto thread = _threadList.GetThread(_sampledThreadId);
  ASSERT_NE(thread, nullptr);
  ASSERT_TRUE(WaitForThreadToBlockOnObject(thread->GetOsThreadHandle()));

  CollectWall(loop, thread, 10ms, 10ms, {true, kUserRequestWaitReason, false});
  ASSERT_EQ(thread->GetLastWaitSampleTimestamp(), 10ms);
  // Running breaks the wait even without a CPU delta or an intervening wall query.
  EXPECT_FALSE(CollectCpu(loop, thread, {true, thread->GetCpuConsumption(), false}));
  EXPECT_EQ(thread->GetLastWaitSampleTimestamp(), 0ns);
  CollectWall(loop, thread, 30ms, 20ms, {true, kUserRequestWaitReason, false});

  std::vector<Sample> samples;
  ASSERT_EQ(_wallTimeProvider.MoveSamples(samples), 2u);
  const auto waitOffset = _wallTimeProvider.GetValueOffsets()[1];
  EXPECT_EQ(samples[0].GetValues()[waitOffset], std::chrono::nanoseconds(10ms).count());
  EXPECT_EQ(samples[1].GetValues()[waitOffset], std::chrono::nanoseconds(10ms).count());
}

TEST_F(StackSamplerLoopTests, KnownNonWaitEndsWaitEvenWhenStackCaptureFails) {
  auto loop = CreateLoop(10ms);
  auto thread = std::make_shared<ThreadInfo>(1, nullptr);  // cannot capture a stack
  auto replay = [&](std::tuple<bool, ULONG, bool> middle,
                    std::chrono::nanoseconds expectedWait) {
    thread->ResetWait();
    EXPECT_EQ(thread->ConsumeWaitDuration(10ms, 10ms), 10ms);
    CollectWall(*loop, thread, 20ms, 10ms, middle);
    EXPECT_EQ(DrainSamples(), 0u);
    EXPECT_EQ(thread->ConsumeWaitDuration(30ms, 10ms), expectedWait);
  };

  replay({false, WAIT_REASON_NONE, false}, 10ms);
  replay({false, WAIT_REASON_NONE, true}, 20ms);
  replay({true, kUserRequestWaitReason, false}, 20ms);
}

TEST_F(StackSamplerLoopTests, WallPassRestartsWaitBeyondCpuBudget) {
  CpuTimeProvider cpu(_registry);
  Sample::SetValuesCount(_registry.GetValueTypes().size());
  _configuration.SetCpuWallTimeSamplingPeriod(10ms);
  _configuration.SetCpuThreadsThreshold(1);
  _configuration.SetWalltimeThreadsThreshold(2);
  StackSamplerLoop loop(&_configuration, &_threadList, &cpu, &_wallTimeProvider);

  ScopedHandle capturesDone(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(capturesDone.IsValid());
  std::atomic<bool> firstWaitEnded{false};
  std::jthread worker([&](std::stop_token stop) {
    std::stop_callback release(stop, [&] {
      ::SetEvent(capturesDone);
      ::SetEvent(_releaseEvent);
    });
    ::WaitForSingleObject(capturesDone, INFINITE);
    firstWaitEnded = true;
    ::WaitForSingleObject(_releaseEvent, INFINITE);
  });
  const auto tid = ::GetThreadId(worker.native_handle());
  auto handle = ::OpenThread(
      THREAD_QUERY_INFORMATION | THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tid
  );
  ASSERT_NE(handle, nullptr);
  _threadList.AddThread(tid, handle);
  auto thread = _threadList.GetThread(tid);
  ASSERT_NE(thread, nullptr);
  ASSERT_TRUE(WaitForThreadToBlockOnObject(_sampledThread.native_handle()));
  ASSERT_TRUE(WaitForThreadToBlockOnObject(handle));

  CollectWall(loop, thread, 10ms, 10ms, {true, kUserRequestWaitReason, false});
  CollectWall(loop, thread, 20ms, 10ms, {false, WAIT_REASON_NONE, false});
  EXPECT_EQ(thread->GetLastWaitSampleTimestamp(), 0ns);
  ASSERT_EQ(DrainSamples(), 2u);

  // Make the worker run past both suspend/resume pairs before checking its new
  // wait. Otherwise the OS query can still see the original wait ending.
  ASSERT_TRUE(::SetEvent(capturesDone));
  ASSERT_TRUE(WaitUntil([&] { return firstWaitEnded.load(); }));
  ASSERT_TRUE(WaitForThreadToBlockOnObject(handle));
  // Only the wall pass reaches the second worker on this iteration.
  RunIteration(loop);
  std::vector<Sample> samples;
  ASSERT_EQ(_wallTimeProvider.MoveSamples(samples), 2u);
  ASSERT_EQ(samples.back().GetThreadInfo(), thread);
  const auto waitOffset = _wallTimeProvider.GetValueOffsets()[1];
  EXPECT_EQ(
      samples.back().GetValues()[waitOffset], std::chrono::nanoseconds(10ms).count()
  );
}

TEST_F(StackSamplerLoopTests, CpuOnlyDoesNotRecordWaits) {
  auto config = ConfigWithoutWallTime(true);
  ASSERT_TRUE(config.IsCpuProfilingEnabled());
  ASSERT_FALSE(config.IsWallTimeProfilingEnabled());
  CpuTimeProvider cpu(_registry);
  Sample::SetValuesCount(_registry.GetValueTypes().size());
  StackSamplerLoop loop(&config, &_threadList, &cpu, &_wallTimeProvider);
  auto thread = _threadList.GetThread(_sampledThreadId);
  ASSERT_NE(thread, nullptr);
  ASSERT_TRUE(WaitForThreadToBlockOnObject(thread->GetOsThreadHandle()));

  RunIteration(loop);
  EXPECT_EQ(DrainSamples(), 0u);
  EXPECT_EQ(thread->GetLastWaitSampleTimestamp(), 0ns);

  // Exercise a positive CPU sample as well as the parked worker's iteration.
  ASSERT_TRUE(
      CollectCpu(loop, thread, {true, thread->GetCpuConsumption() + 1ms, false})
  );
  std::vector<Sample> samples;
  ASSERT_EQ(cpu.MoveSamples(samples), 1u);
  EXPECT_EQ(samples[0].GetValues()[_wallTimeProvider.GetValueOffsets()[1]], 0);
  EXPECT_EQ(DrainSamples(), 0u);
  EXPECT_EQ(thread->GetLastWaitSampleTimestamp(), 0ns);
}

TEST_F(StackSamplerLoopTests, DisabledProvidersDoNotRecordWaits) {
  auto config = ConfigWithoutWallTime(false);
  ASSERT_FALSE(config.IsCpuProfilingEnabled());
  ASSERT_FALSE(config.IsWallTimeProfilingEnabled());
  CpuTimeProvider cpu(_registry);
  Sample::SetValuesCount(_registry.GetValueTypes().size());
  StackSamplerLoop loop(&config, &_threadList, &cpu, &_wallTimeProvider);
  auto thread = _threadList.GetThread(_sampledThreadId);
  ASSERT_NE(thread, nullptr);
  ASSERT_TRUE(WaitForThreadToBlockOnObject(thread->GetOsThreadHandle()));

  ASSERT_TRUE(loop.Start());
  ASSERT_FALSE(IsRunning(loop));
  RunIteration(loop);
  std::vector<Sample> samples;
  EXPECT_EQ(cpu.MoveSamples(samples), 0u);
  EXPECT_EQ(DrainSamples(), 0u);
  EXPECT_EQ(thread->GetLastWaitSampleTimestamp(), 0ns);
}

TEST_F(StackSamplerLoopTests, RestartClearsWaitBeforeCpuOnlyIteration) {
  CpuTimeProvider cpu(_registry);
  Sample::SetValuesCount(_registry.GetValueTypes().size());
  auto thread = _threadList.GetThread(_sampledThreadId);
  ASSERT_NE(thread, nullptr);
  ASSERT_TRUE(WaitForThreadToBlockOnObject(thread->GetOsThreadHandle()));
  {
    StackSamplerLoop loop(&_configuration, &_threadList, &cpu, &_wallTimeProvider);
    CollectWall(loop, thread, 10ms, 10ms, {true, kUserRequestWaitReason, false});
    ASSERT_EQ(DrainSamples(), 1u);
    ASSERT_EQ(thread->GetLastWaitSampleTimestamp(), 10ms);
  }

  _threadList.ResetProfilingState();
  ASSERT_EQ(thread->GetLastWaitSampleTimestamp(), 0ns);
  auto config = ConfigWithoutWallTime(true);
  ASSERT_TRUE(config.IsCpuProfilingEnabled());
  ASSERT_FALSE(config.IsWallTimeProfilingEnabled());
  StackSamplerLoop restarted(&config, &_threadList, &cpu, &_wallTimeProvider);
  ASSERT_TRUE(WaitForThreadToBlockOnObject(thread->GetOsThreadHandle()));
  RunIteration(restarted);
  EXPECT_EQ(DrainSamples(), 0u);
  EXPECT_EQ(thread->GetLastWaitSampleTimestamp(), 0ns);
}

TEST_F(StackSamplerLoopTests, RunningEndsWaitWithoutCpuDeltaOrCapturedStack) {
  CpuTimeProvider cpu(_registry);
  Sample::SetValuesCount(_registry.GetValueTypes().size());
  StackSamplerLoop loop(&_configuration, &_threadList, &cpu, nullptr);
  auto thread = std::make_shared<ThreadInfo>(1, nullptr);  // cannot capture a stack
  thread->SetCpuConsumption(4ms, 1ms);
  thread->ConsumeWaitDuration(10ms, 5ms);

  EXPECT_FALSE(CollectCpu(loop, thread, {true, 4ms, false}));
  EXPECT_EQ(thread->GetLastWaitSampleTimestamp(), 0ns);
  EXPECT_EQ(thread->GetCpuTimestamp(), 1ms);
  EXPECT_EQ(thread->ConsumeWaitDuration(30ms, 5ms), 5ms);

  // Without a thread state, only an increase in consumption proves it ran.
  EXPECT_FALSE(CollectCpu(loop, thread, {false, 4ms, true}));
  EXPECT_EQ(thread->GetLastWaitSampleTimestamp(), 30ms);
  EXPECT_TRUE(CollectCpu(loop, thread, {false, 5ms, true}));
  EXPECT_EQ(thread->GetLastWaitSampleTimestamp(), 0ns);
  EXPECT_EQ(thread->GetCpuConsumption(), 5ms);
  std::vector<Sample> samples;
  EXPECT_EQ(cpu.MoveSamples(samples), 0u);
}

TEST_F(StackSamplerLoopTests, StartAfterStopIsIgnored) {
  auto loop = CreateLoop(kFastPeriod);
  ASSERT_TRUE(loop->Start());
  ASSERT_TRUE(WaitForSamples()) << "loop did not sample";
  loop->Stop();
  DrainSamples();

  EXPECT_FALSE(loop->Start());
  EXPECT_FALSE(IsRunning(*loop));

  auto neverStarted = CreateLoop(kFastPeriod);
  neverStarted->Stop();
  EXPECT_FALSE(neverStarted->Start());
  EXPECT_FALSE(IsRunning(*neverStarted));

  EXPECT_EQ(DrainSamples(), 0u);
}

TEST_F(StackSamplerLoopTests, StopWakesLoopWaitingForNextIteration) {
  auto loop = CreateLoop(kNeverElapsingPeriod);

  loop->Start();
  ScopedHandle hLoopThread = DuplicateLoopThreadHandle(*loop);
  ASSERT_TRUE(hLoopThread.IsValid());
  EXPECT_TRUE(WaitForThreadToBlockOnObject(hLoopThread));

  loop->Stop();
  EXPECT_EQ(::WaitForSingleObject(hLoopThread, 0), WAIT_OBJECT_0);
  EXPECT_FALSE(IsRunning(*loop));
  EXPECT_EQ(DrainSamples(), 0u);
}

TEST_F(StackSamplerLoopTests, StopIsIdempotentInEveryState) {
  auto neverStarted = CreateLoop(kFastPeriod);
  neverStarted->Stop();
  neverStarted->Stop();
  EXPECT_FALSE(IsRunning(*neverStarted));

  auto loop = CreateLoop(kFastPeriod);
  loop->Start();
  ASSERT_TRUE(WaitForSamples()) << "loop did not sample";
  loop->Stop();
  loop->Stop();
  EXPECT_FALSE(IsRunning(*loop));
}

TEST_F(StackSamplerLoopTests, StartWhileRunningKeepsCurrentRun) {
  auto loop = CreateLoop(kNeverElapsingPeriod);

  ASSERT_TRUE(loop->Start());
  ScopedHandle hLoopThread = DuplicateLoopThreadHandle(*loop);
  ASSERT_TRUE(hLoopThread.IsValid());

  EXPECT_TRUE(loop->Start());
  ScopedHandle hCurrentLoopThread = DuplicateLoopThreadHandle(*loop);
  ASSERT_TRUE(hCurrentLoopThread.IsValid());
  EXPECT_EQ(::GetThreadId(hCurrentLoopThread), ::GetThreadId(hLoopThread));

  loop->Stop();
  EXPECT_FALSE(IsRunning(*loop));
}

TEST_F(StackSamplerLoopTests, DestructionStopsWaitingLoop) {
  auto loop = CreateLoop(kNeverElapsingPeriod);

  loop->Start();
  ScopedHandle hLoopThread = DuplicateLoopThreadHandle(*loop);
  ASSERT_TRUE(hLoopThread.IsValid());
  EXPECT_TRUE(WaitForThreadToBlockOnObject(hLoopThread));

  loop.reset();

  EXPECT_EQ(::WaitForSingleObject(hLoopThread, 0), WAIT_OBJECT_0)
      << "loop thread still running after destruction";
  EXPECT_EQ(DrainSamples(), 0u);
}

TEST_F(StackSamplerLoopTests, NoSampleIsTakenAfterStopRequest) {
  auto loop = CreateLoop(kFastPeriod);

  // a single iteration may capture no stack while the sampled thread starts
  ASSERT_TRUE(WaitUntil([this, &loop] {
    RunIteration(*loop);
    return DrainSamples() > 0;
  })) << "iterations without stop request did not sample";

  RequestStop(*loop);
  for (int i = 0; i < 10; i++) {
    RunIteration(*loop);
    RunWalltimeIteration(*loop);
  }
  EXPECT_EQ(DrainSamples(), 0u);
}

TEST_F(StackSamplerLoopTests, StartWithNothingToSampleSucceedsWithoutThread) {
  auto loop = std::make_unique<StackSamplerLoop>(
      &_configuration, &_threadList, nullptr, nullptr
  );

  EXPECT_TRUE(loop->Start());
  EXPECT_FALSE(IsRunning(*loop));
  loop->Stop();
}

TEST_F(StackSamplerLoopTests, CpuAndWallSamplesKeepEachThreadsHangId) {
  CpuTimeProvider cpu(_registry);
  Sample::SetValuesCount(_registry.GetValueTypes().size());
  std::atomic<bool> park{false};
  std::vector<std::jthread> workers;
  std::map<DWORD, uint64_t> expected;
  for (uint64_t id : {21u, 22u, 0u}) {
    workers.emplace_back([&](std::stop_token stop) {
      while (!stop.stop_requested()) {
        if (park.load(std::memory_order_relaxed)) {
          ::WaitForSingleObject(_releaseEvent, 50);
        }
      }
    });
    auto handle = workers.back().native_handle();
    auto tid = ::GetThreadId(handle);
    HANDLE duplicate = nullptr;
    ASSERT_TRUE(
        ::DuplicateHandle(
            ::GetCurrentProcess(),
            handle,
            ::GetCurrentProcess(),
            &duplicate,
            0,
            FALSE,
            DUPLICATE_SAME_ACCESS
        )
    );
    _threadList.AddThread(tid, duplicate);
    _threadList.GetThread(tid)->SetCurrentHangId(id);
    expected[tid] = id;
  }
  StackSamplerLoop loop(&_configuration, &_threadList, &cpu, &_wallTimeProvider);
  auto check = [&](CollectorBase& provider, bool checkWait) {
    std::set<DWORD> seen;
    return WaitUntil([&] {
      RunIteration(loop);
      std::vector<Sample> samples;
      provider.MoveSamples(samples);
      for (auto& sample : samples) {
        auto tid = sample.GetThreadInfo()->GetThreadId();
        if (!expected.contains(tid)) continue;
        EXPECT_EQ(sample.GetHangId(), expected.at(tid));
        if (checkWait) {
          auto wait = sample.GetValues()[_wallTimeProvider.GetValueOffsets()[1]];
          if (wait == 0) {
            continue;  // the worker hasn't parked yet
          }
          EXPECT_GT(wait, 0);
        }
        seen.insert(tid);
      }
      return seen.size() == expected.size();
    });
  };
  EXPECT_TRUE(check(cpu, false));
  DrainSamples();
  park = true;
  EXPECT_TRUE(check(_wallTimeProvider, true));
}

TEST_F(
    StackSamplerLoopTests,
    MatchingObservationStreamProducesIdenticalWaitTotalsWithAndWithoutLiveId
) {
  auto thread = _threadList.GetThread(_sampledThreadId);
  ASSERT_NE(thread, nullptr);
  ASSERT_TRUE(WaitForThreadToBlockOnObject(thread->GetOsThreadHandle()))
      << "sampled worker never reached its wait";

  auto replay = [&](uint64_t liveId) {
    _threadList.ResetProfilingState();
    _configuration.SetCpuWallTimeSamplingPeriod(5ms);
    StackSamplerLoop loop(&_configuration, &_threadList, nullptr, &_wallTimeProvider);
    thread->SetCurrentHangId(liveId);

    CollectWall(loop, thread, 10ms, 5ms, {true, kUserRequestWaitReason, false});
    CollectWall(loop, thread, 16ms, 6ms, {true, kUserRequestWaitReason, false});
    // Both failure and a successful non-wait must discard a stale reason.
    CollectWall(loop, thread, 21ms, 5ms, {true, kUserRequestWaitReason, true});
    CollectWall(loop, thread, 26ms, 5ms, {false, kUserRequestWaitReason, false});
    EXPECT_FALSE(CollectCpu(loop, thread, {true, thread->GetCpuConsumption(), false}));
    CollectWall(loop, thread, 35ms, 9ms, {true, kUserRequestWaitReason, false});

    std::vector<Sample> samples;
    _wallTimeProvider.MoveSamples(samples);
    return samples;
  };

  auto withoutId = replay(0);
  auto withId = replay(42);
  ASSERT_EQ(withoutId.size(), 5u);
  ASSERT_EQ(withId.size(), 5u);

  const auto wallOffset = _wallTimeProvider.GetValueOffsets()[0];
  const auto waitOffset = _wallTimeProvider.GetValueOffsets()[1];
  int64_t totalWithout = 0;
  int64_t totalWith = 0;
  for (size_t i = 0; i < withoutId.size(); ++i) {
    EXPECT_EQ(withoutId[i].GetHangId(), 0u);
    EXPECT_EQ(withId[i].GetHangId(), 42u);
    EXPECT_EQ(withId[i].GetValues()[wallOffset], withoutId[i].GetValues()[wallOffset]);
    EXPECT_EQ(withId[i].GetValues()[waitOffset], withoutId[i].GetValues()[waitOffset]);
    totalWithout += withoutId[i].GetValues()[waitOffset];
    totalWith += withId[i].GetValues()[waitOffset];
  }
  EXPECT_EQ(totalWith, totalWithout);
  EXPECT_EQ(withId[0].GetValues()[waitOffset], std::chrono::nanoseconds(5ms).count());
  EXPECT_EQ(withId[1].GetValues()[waitOffset], std::chrono::nanoseconds(6ms).count());
  EXPECT_EQ(withId[2].GetValues()[waitOffset], 0);
  EXPECT_EQ(withId[3].GetValues()[waitOffset], 0);
  EXPECT_EQ(withId[4].GetValues()[waitOffset], std::chrono::nanoseconds(5ms).count());
}

TEST_F(
    StackSamplerLoopTests, NonWallSampleDoesNotChargeWaitAndUnrelatedThreadIsUnaffected
) {
  CpuTimeProvider cpu(_registry);
  Sample::SetValuesCount(_registry.GetValueTypes().size());
  _configuration.SetCpuWallTimeSamplingPeriod(5ms);
  _configuration.SetCpuThreadsThreshold(1);
  _configuration.SetWalltimeThreadsThreshold(1);
  StackSamplerLoop loop(&_configuration, &_threadList, &cpu, &_wallTimeProvider);

  auto thread = _threadList.GetThread(_sampledThreadId);
  ASSERT_NE(thread, nullptr);
  ASSERT_TRUE(WaitForThreadToBlockOnObject(thread->GetOsThreadHandle()))
      << "sampled worker never reached its wait";

  // Add an unrelated thread that must keep its own live ID and wait baseline.
  std::jthread otherWorker([this](std::stop_token stop) {
    while (!stop.stop_requested()) {
      ::WaitForSingleObject(_releaseEvent, 50);
    }
  });
  HANDLE otherHandle = nullptr;
  ASSERT_TRUE(
      ::DuplicateHandle(
          ::GetCurrentProcess(),
          otherWorker.native_handle(),
          ::GetCurrentProcess(),
          &otherHandle,
          0,
          FALSE,
          DUPLICATE_SAME_ACCESS
      )
  );
  DWORD otherTid = ::GetThreadId(otherHandle);
  _threadList.AddThread(otherTid, otherHandle);
  auto otherThread = _threadList.GetThread(otherTid);
  ASSERT_NE(otherThread, nullptr);
  otherThread->SetCurrentHangId(0);
  otherThread->ConsumeWaitDuration(100ms, 5ms);

  thread->SetCurrentHangId(77);
  thread->ConsumeWaitDuration(10ms, 5ms);

  // Even if a wait reason is passed on a CPU sample, wait time is never charged.
  CollectSample(
      loop, thread, 25ms, 4ms, PROFILING_TYPE::CpuTime, kUserRequestWaitReason, 77
  );
  EXPECT_EQ(thread->GetLastWaitSampleTimestamp(), 10ms);

  std::vector<Sample> cpuSamples;
  ASSERT_EQ(cpu.MoveSamples(cpuSamples), 1u);
  EXPECT_EQ(cpuSamples[0].GetHangId(), 77u);
  EXPECT_EQ(cpuSamples[0].GetValues()[_wallTimeProvider.GetValueOffsets()[1]], 0);
  EXPECT_EQ(DrainSamples(), 0u);

  // Both passes reach their budget on the first thread, skipping the other.
  RunIteration(loop);
  EXPECT_EQ(otherThread->GetCurrentHangId(), 0u);
  EXPECT_EQ(otherThread->GetLastWaitSampleTimestamp(), 100ms);
  EXPECT_EQ(otherThread->ConsumeWaitDuration(125ms, 5ms), 25ms);
}

TEST_F(StackSamplerLoopTests, DestructionWithoutStartIsSafe) {
  auto loop = CreateLoop(kFastPeriod);
  loop->Stop();
  loop.reset();

  loop = CreateLoop(kFastPeriod);
  loop.reset();
  EXPECT_EQ(DrainSamples(), 0u);
}
