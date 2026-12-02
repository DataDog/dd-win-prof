// Copyright 2026 Datadog, Inc. SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "TagsHelper.h"

namespace dd_win_prof {

enum class StandaloneHttpSendResult {
  Accepted,
  Rejected,
  TransportError,
  PreSendFailed
};

struct StandaloneHttpExporterConfig {
  std::string endpoint;
  std::string apiKey;
  std::string libraryName;
  std::string libraryVersion;
  std::string family;
  uint64_t timeoutMs = 10000;
  bool agentless = false;
  tags stableTags;
};

struct StandaloneHttpProfile {
  std::span<const uint8_t> bytes;
  int64_t startUnixTimeMs = 0;
  int64_t endUnixTimeMs = 0;
  std::string_view internalMetadataJson;
  const tags* additionalTags = nullptr;
};

class StandaloneHttpExporter {
 public:
  virtual ~StandaloneHttpExporter() = default;
  virtual StandaloneHttpSendResult Send(const StandaloneHttpProfile& profile) = 0;
  virtual void Cleanup(bool skipExporterCleanup) noexcept = 0;
};

// Creates a standalone HTTP exporter when DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER
// is enabled. Returns nullptr when disabled at compile time or on init failure.
std::unique_ptr<StandaloneHttpExporter> CreateStandaloneHttpExporter(
    const StandaloneHttpExporterConfig& config
);

}  // namespace dd_win_prof
