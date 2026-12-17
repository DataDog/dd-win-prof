// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2026 Datadog, Inc.

#include <Windows.h>

#include <cstdio>
#include <cstdlib>

#include "ProbeState.h"

namespace {
using namespace dd_ui_hang;
constexpr uint64_t ms = 1'000'000;
static_assert(kTickMs == 32 && kThresholdNs == 96 * ms);
static_assert(noexcept(DDUIHangActiveId(nullptr)));

// Keep checks active in Release without requiring a test framework.
#define CHECK(condition)                                                   \
  do {                                                                     \
    if (!(condition)) {                                                    \
      std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(EXIT_FAILURE);                                             \
    }                                                                      \
  } while (false)

struct FakeInput : ProbeInput {
  Timestamp now{};
  Probe message{};
  bool succeed = true;
  ProbeState* acknowledgeDuringPost = nullptr;

  Timestamp Now() noexcept override { return now; }
  bool Post(Probe probe) noexcept override {
    message = probe;
    if (acknowledgeDuringPost) acknowledgeDuringPost->Acknowledge(probe);
    return succeed;
  }
  void SetMs(uint64_t time) { now = {time * ms, (1000 + time) * ms}; }
};

void DelayedRecoveryKeepsBothSnapshots() {
  FakeInput input;
  ProbeState state(42, 7, input);
  input.SetMs(0);
  CHECK(state.TryPost());
  CHECK(!state.TryPost());
  input.SetMs(32);
  CHECK(!state.Check());
  input.SetMs(64);
  CHECK(!state.Check());
  CHECK(state.ActiveId() == 0);

  input.SetMs(96);
  const auto start = state.Check();
  CHECK(start && start->phase == DD_UI_HANG_DETECTED);
  CHECK(start->size == sizeof(DDUIHangEvent) && start->uiThreadId == 42);
  CHECK(start->token != 0 && state.ActiveId() == start->token);
  CHECK(start->postedUnixNs == 1000 * ms && start->detectedUnixNs == 1096 * ms);
  CHECK(start->elapsedToDetectionNs == 96 * ms && start->initialDurationNs == 32 * ms);
  CHECK(!state.TryPost() && !state.Check());

  input.SetMs(140);
  state.Acknowledge(input.message);
  CHECK(state.ActiveId() == 0);
  CHECK(!state.TryPost());
  input.SetMs(500);
  state.Acknowledge(input.message);
  const auto end = state.Check();
  CHECK(end && end->phase == DD_UI_HANG_RECOVERED && end->token == start->token);
  CHECK(
      end->uiThreadId == start->uiThreadId && end->postedUnixNs == start->postedUnixNs
  );
  CHECK(
      end->detectedUnixNs == start->detectedUnixNs &&
      end->acknowledgedUnixNs == 1140 * ms
  );
  CHECK(
      end->durationNs == 140 * ms &&
      end->durationNs - end->elapsedToDetectionNs == 44 * ms
  );
  CHECK(end->initialDurationNs == 32 * ms);
  CHECK(start->acknowledgedUnixNs == 0 && start->durationNs == 0);
  CHECK(!state.Check() && !state.Stop());
}

void FailedAndAcknowledgedPostsNeverCommit() {
  FakeInput input;
  ProbeState state(42, 7, input);
  input.succeed = false;
  CHECK(!state.TryPost());
  input.SetMs(200);
  CHECK(!state.Check());

  input.succeed = true;
  input.acknowledgeDuringPost = &state;
  CHECK(state.TryPost());
  input.SetMs(400);
  CHECK(!state.Check());
  input.acknowledgeDuringPost = nullptr;
  CHECK(state.TryPost());
  input.SetMs(496);
  // Threshold reached, but the UI wins before the watchdog commits.
  state.Acknowledge(input.message);
  CHECK(!state.Check() && state.ActiveId() == 0);
  CHECK(state.TryPost());
  CHECK(!state.Stop());
  state.Acknowledge(input.message);
  CHECK(!state.Check() && !state.TryPost());
}

void TimeBeforeEnqueueDoesNotCountAsPending() {
  struct DelayedPost : FakeInput {
    bool Post(Probe probe) noexcept override {
      SetMs(100);  // watchdog descheduled before the message reaches the queue
      return FakeInput::Post(probe);
    }
  } input;
  ProbeState state(42, 7, input);
  input.SetMs(0);
  CHECK(state.TryPost());
  input.SetMs(132);
  CHECK(!state.Check() && state.ActiveId() == 0);
  input.SetMs(195);
  CHECK(!state.Check());
  input.SetMs(196);
  const auto start = state.Check();
  CHECK(start && start->postedUnixNs == 1100 * ms);
  CHECK(start->elapsedToDetectionNs == 96 * ms && start->initialDurationNs == ms);
  input.SetMs(210);
  state.Acknowledge(input.message);
  const auto end = state.Check();
  CHECK(end && end->durationNs == 110 * ms);
}

void ThresholdUsesMonotonicCommitTime() {
  FakeInput input;
  ProbeState state(42, 7, input);
  input.SetMs(10);
  CHECK(state.TryPost());
  input.now = {106 * ms - 1, 9999 * ms};
  CHECK(!state.Check());
  // The watchdog runs late and the wall clock steps backwards.
  input.now = {130 * ms, 50 * ms};
  const auto start = state.Check();
  CHECK(start && start->elapsedToDetectionNs == 120 * ms);
  CHECK(start->initialDurationNs == 24 * ms + 1);
  CHECK(start->detectedUnixNs == start->postedUnixNs + 1);
  input.now = {130 * ms, 1};
  state.Acknowledge(input.message);
  const auto end = state.Stop();
  CHECK(end && end->acknowledgedUnixNs == start->detectedUnixNs + 1);
  CHECK(end->durationNs == start->elapsedToDetectionNs + 1);
  CHECK(!state.Stop());
}

void RestartRejectsStaleMessagesAndAdvancesToken() {
  FakeInput input;
  ProbeState first(42, 7, input);
  CHECK(first.TryPost());
  const Probe stale = input.message;
  input.SetMs(96);
  const auto start = first.Check();
  CHECK(start && !first.Stop() && first.ActiveId() == 0);
  first.Acknowledge(stale);
  CHECK(!first.Check());

  ProbeState next(42, 8, input);
  CHECK(next.TryPost());
  next.Acknowledge(stale);
  CHECK(!next.TryPost());
  const Probe previous = input.message;
  next.Acknowledge(previous);
  CHECK(next.TryPost());
  next.Acknowledge(previous);
  input.SetMs(192);
  const auto restarted = next.Check();
  CHECK(restarted && restarted->token > start->token);
  next.Acknowledge(previous);
  CHECK(next.ActiveId() == restarted->token);
  input.now = {200 * ms, 9999 * ms};
  next.Acknowledge(input.message);
  const auto recovered = next.Check();
  CHECK(recovered && recovered->durationNs == 104 * ms);
  CHECK(recovered->acknowledgedUnixNs == 9999 * ms);
}
}  // namespace

int main() {
  DelayedRecoveryKeepsBothSnapshots();
  FailedAndAcknowledgedPostsNeverCommit();
  TimeBeforeEnqueueDoesNotCountAsPending();
  ThresholdUsesMonotonicCommitTime();
  RestartRejectsStaleMessagesAndAdvancesToken();
}
