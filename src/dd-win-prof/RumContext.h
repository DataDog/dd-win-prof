// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct RumSessionRecord {
  int64_t timestamp_ms{0};  // milliseconds since Unix epoch (session start)
  int64_t duration_ms{0};   // session duration in milliseconds
  std::string session_id;
};

// Process-scoped RUM state read by each run's exporter at export time. It never holds
// a pointer to an exporter, so exporters of successive runs read the same state.
// Records completed while no run exports stay buffered for the next run: an HTTP run
// sends them, a callback run discards them.
class IRumRecordProvider {
 public:
  virtual ~IRumRecordProvider() = default;

  // Returns the write-once application ID (empty until set).
  virtual std::string GetApplicationId() const = 0;

  // Swaps the internal completed-session buffer into 'records'.
  virtual void ConsumeSessionRecords(std::vector<RumSessionRecord>& records) = 0;

  // Returns the currently active session_id (may be empty if no session set yet).
  virtual std::string GetCurrentSessionId() const = 0;
};
