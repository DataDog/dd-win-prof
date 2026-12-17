// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2026 Datadog, Inc.

#pragma once

#include <atomic>
#include <mutex>
#include <optional>

#include "dd-windows-ui-hang.h"

namespace dd_ui_hang {
inline constexpr uint32_t kTickMs = 32;
inline constexpr uint64_t kThresholdNs = 96'000'000;

struct Timestamp {
  uint64_t monotonicNs;
  uint64_t unixNs;
};

// The runtime supplies a fresh generation for each registration. A delayed
// message must match both this registration and the outstanding post.
struct Probe {
  uintptr_t generation;
  uintptr_t sequence;
};

class ProbeInput {
 public:
  virtual Timestamp Now() noexcept = 0;  // short, non-reentrant clock read
  virtual bool Post(Probe probe) noexcept = 0;

 protected:
  ~ProbeInput() = default;
};

class ProbeState {
 public:
  ProbeState(uint32_t uiThreadId, uintptr_t generation, ProbeInput& input);

  // Single watchdog: check, deliver any returned snapshot outside the lock,
  // then try to post. Stop replaces the final check during shutdown.
  bool TryPost();
  std::optional<DDUIHangEvent> Check();
  // The stopping caller can clear the ID even during a blocked callback.
  // Only the watchdog drains a committed recovery via Stop().
  void Disarm();
  std::optional<DDUIHangEvent> Stop();

  void Acknowledge(Probe probe);                                   // UI thread
  uint64_t ActiveId() const noexcept { return _activeId.load(); }  // sampler

 private:
  enum class State { Idle, Pending, Active, Recovered, Draining, Stopped };

  ProbeInput& _input;
  const uint32_t _uiThreadId;
  Probe _probe;
  std::mutex _mutex;
  State _state = State::Idle;
  Timestamp _post{};
  uint64_t _lastCheckNs = 0;
  DDUIHangEvent _event{};
  std::atomic<uint64_t> _activeId{0};
};
}  // namespace dd_ui_hang
