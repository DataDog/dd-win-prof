// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2026 Datadog, Inc.

#include "ProbeState.h"

#include <algorithm>

namespace dd_ui_hang {
namespace {
static_assert(std::atomic<uint64_t>::is_always_lock_free);
std::atomic<uint64_t> lastToken{0};
}  // namespace

ProbeState::ProbeState(uint32_t uiThreadId, uintptr_t generation, ProbeInput& input)
    : _input(input), _uiThreadId(uiThreadId), _probe{generation, 0} {}

bool ProbeState::TryPost() {
  {
    std::lock_guard lock(_mutex);
    if (_state != State::Idle) return false;

    ++_probe.sequence;
    _state = State::Pending;
  }

  // The UI can acknowledge before Post returns. Never hold the lock across it.
  const bool posted = _input.Post(_probe);

  std::lock_guard lock(_mutex);
  if (_state != State::Pending) return posted;
  if (!posted) {
    _state = State::Idle;
    return false;
  }

  // Time spent waiting to enqueue the message says nothing about UI responsiveness.
  _post = _input.Now();
  _lastCheckNs = _post.monotonicNs;
  return true;
}

std::optional<DDUIHangEvent> ProbeState::Check() {
  std::lock_guard lock(_mutex);
  if (_state == State::Recovered) {
    _state = State::Idle;
    return _event;
  }
  if (_state != State::Pending) return std::nullopt;

  // Check the threshold and timestamp the commit in the same critical section.
  // A delayed watchdog uses the actual commit time, not a scheduled tick time.
  const auto now = _input.Now();
  if (now.monotonicNs < _lastCheckNs) return std::nullopt;
  const auto elapsed = now.monotonicNs - _post.monotonicNs;
  if (elapsed < kThresholdNs) {
    _lastCheckNs = now.monotonicNs;
    return std::nullopt;
  }

  _event = {};
  _event.size = sizeof(_event);
  _event.phase = DD_UI_HANG_DETECTED;
  _event.token = ++lastToken;
  _event.uiThreadId = _uiThreadId;
  // Leave room for strictly ordered endpoints even at the clock's upper limit.
  _event.postedUnixNs = (std::min)(_post.unixNs, UINT64_MAX - 2);
  _event.detectedUnixNs =
      std::clamp(now.unixNs, _event.postedUnixNs + 1, UINT64_MAX - 1);
  _event.elapsedToDetectionNs = (std::min)(elapsed, UINT64_MAX - 1);
  _event.initialDurationNs =
      _event.elapsedToDetectionNs - (_lastCheckNs - _post.monotonicNs);
  _state = State::Active;
  _activeId.store(_event.token);
  return _event;
}

void ProbeState::Acknowledge(Probe probe) {
  std::lock_guard lock(_mutex);
  if (probe.generation != _probe.generation || probe.sequence != _probe.sequence) {
    return;
  }
  if (_state == State::Pending) {
    _state = State::Idle;
    return;
  }
  if (_state != State::Active) return;

  const auto now = _input.Now();
  _activeId.store(0);
  _event.phase = DD_UI_HANG_RECOVERED;
  _event.acknowledgedUnixNs = (std::max)(now.unixNs, _event.detectedUnixNs + 1);
  const auto elapsed =
      (std::max)(now.monotonicNs, _post.monotonicNs) - _post.monotonicNs;
  _event.durationNs = (std::max)(elapsed, _event.elapsedToDetectionNs + 1);
  _state = State::Recovered;
}

void ProbeState::Disarm() {
  std::lock_guard lock(_mutex);
  _activeId.store(0);
  _state = (_state == State::Recovered || _state == State::Draining) ? State::Draining
                                                                     : State::Stopped;
}

std::optional<DDUIHangEvent> ProbeState::Stop() {
  std::lock_guard lock(_mutex);
  const bool recovered = _state == State::Recovered || _state == State::Draining;
  _state = State::Stopped;
  _activeId.store(0);
  if (recovered) return _event;
  return std::nullopt;
}
}  // namespace dd_ui_hang
