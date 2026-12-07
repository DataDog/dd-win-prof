// Copyright 2026 Datadog, Inc. SPDX-License-Identifier: Apache-2.0
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "Configuration.h"
#include "PprofAggregator.h"
#include "ProfilingErrorCode.h"
#include "RumContext.h"
#include "Sample.h"
#include "StandaloneHttpExporter.h"
#include "Symbolication.h"
#include "TagsHelper.h"
#include "internal/dd-win-rum-private.h"

// Outcome of the single final export attempt. Precedence when several apply: a
// primary delivery failure (build, callback, network), then LocalWriteFailed, then
// NotExported, then Delivered.
enum class FinalExportStatus {
  Delivered,
  NotInitialized,    // never initialized, or released without a final export
  AlreadyFinalized,  // the final export was already attempted; nothing was sent
  ProfileBuildFailed,
  CallbackFailed,
  NetworkFailed,  // transport error or non-2xx response
  // The debug pprof file could not be written, but the primary sink delivered the
  // profile or no primary sink is configured.
  LocalWriteFailed,
  NotExported,  // no callback and HTTP export disabled: nothing to deliver to
  InternalError,
};

const char* ToString(FinalExportStatus status) noexcept;
// True when no configured primary sink failed: Delivered, LocalWriteFailed or
// NotExported. Applies to periodic and final exports.
bool IsExportSuccessful(FinalExportStatus status) noexcept;

// The exporter as seen by ProfilingSession and SamplesCollector. Tests provide their
// own implementation.
class IProfileExporter {
 public:
  virtual ~IProfileExporter() = default;

  virtual bool Initialize() = 0;
  virtual bool Add(std::shared_ptr<Sample> const& sample) = 0;
  virtual bool Export() = 0;
  virtual FinalExportStatus ExportFinal() noexcept = 0;
  virtual void Cleanup(bool skipExporterCleanup) = 0;
};

// Lifecycle: Initialize (retryable until it succeeds) -> Add/Export ->
// ExportFinal (at most one attempt) -> Cleanup/destruction (never exports).
//
// Not thread-safe: callers must serialize Initialize, Add, Export, ExportFinal and
// Cleanup.
class ProfileExporter : public IProfileExporter {
 public:
  ProfileExporter(
      Configuration*,
      std::span<const SampleValueType>,
      IRumRecordProvider* = nullptr,
      ProfilingDataCallback = nullptr,
      void* callbackUserData = nullptr,
      dd_win_prof::ProfileEncodingApi = {}
  );
  ~ProfileExporter() noexcept override;
  ProfileExporter(const ProfileExporter&) = delete;
  ProfileExporter& operator=(const ProfileExporter&) = delete;

  bool Initialize() override;
  bool Add(std::shared_ptr<Sample> const& sample) override;
  bool Export() override;
  FinalExportStatus ExportFinal() noexcept override;
  void Cleanup(bool skipExporterCleanup = false) override;

  bool IsInitialized() const {
    return _state == State::Ready || _state == State::Finalized;
  }
  bool IsFinalized() const { return _state == State::Finalized; }

  // True while the calling thread runs the profiling callback. Lifecycle and
  // registration APIs check it to fail instead of waiting for the lifecycle lock.
  static bool IsInsideProfilingCallback();

  // RUM data read from the record provider for one HTTP export.
  struct RumExportData {
    std::string applicationId;
    std::string recordsJson;
    std::vector<std::string> sessionIds;
    std::vector<std::string> viewIds;
  };

  static std::string SerializeRumRecordsToJson(
      const std::vector<RumViewRecord>& viewRecords,
      const std::vector<RumSessionRecord>& sessionRecords
  );
  static void EscapeJsonString(std::ostream& out, const std::string& s);
  static tags BuildRumTags(
      const std::string& applicationId,
      const std::vector<std::string>& sessionIds,
      const std::vector<std::string>& viewIds = {}
  );

  void SetDebugPprofFileWritingEnabled(bool v) { _debugPprofFileWritingEnabled = v; }
  bool IsDebugPprofFileWritingEnabled() const { return _debugPprofFileWritingEnabled; }
  void SetDebugPprofPrefix(const std::string& p) { _debugPprofPrefix = p; }
  const std::string& GetDebugPprofPrefix() const { return _debugPprofPrefix; }

 private:
  friend class ProfileExporterExportTests;

  enum class State { Created, Ready, Finalized, Released };

  struct FinalProgress {
    bool delivered = false;
    bool callbackNotified = false;
  };

  void ReleaseResources(bool skipExporterCleanup) noexcept;
  bool InitializeHttpExporter();
  FinalExportStatus ExportCurrentProfile(
      bool lastCall,
      int64_t startUnixTimeMs,
      int64_t endUnixTimeMs,
      FinalProgress* progress = nullptr
  );
  bool FinishExport(std::chrono::system_clock::time_point end, bool lastCall);
  dd_win_prof::StandaloneHttpSendResult SendHttp(
      const std::vector<uint8_t>& bytes,
      const RumExportData& rum,
      int64_t startUnixTimeMs,
      int64_t endUnixTimeMs
  );
  bool InternSampleLabels();
  std::optional<ddc_profile_id> InternLocation(uint64_t address);
  std::optional<ddc_profile_id> CreateLabelSet(
      const std::shared_ptr<ThreadInfo>& thread,
      const RumViewContext& view,
      UiHangSampleKind uiHangKind,
      uint64_t hangId
  );
  bool ReportError(ProfilingErrorCode code, bool lastCall);
  bool DeliverProfilingData(const ProfilingData& data);
  RumExportData CollectRumRecords();
  void DiscardRumRecords();
  bool WriteDebugFiles(
      const std::vector<uint8_t>& bytes, const std::string& rum, int64_t endMs
  );

  std::unique_ptr<dd_win_prof::StandaloneHttpExporter> _httpExporter;
  Configuration* _pConfiguration;
  std::vector<SampleValueType> _sampleTypeDefinitions;
  ProfilingDataCallback _profilingDataCallback;
  void* _profilingDataCallbackUserData;
  dd_win_prof::ProfileEncodingApi _encodingApi;
  IRumRecordProvider* _pRumRecordProvider;
  State _state = State::Created;
  bool _exportEnabled = false;
  bool _debugPprofFileWritingEnabled = false;
  std::string _debugPprofPrefix;
  std::unique_ptr<Symbolication> _symbolication;
  std::unique_ptr<dd_win_prof::PprofAggregator> _aggregator;
  // Owned symbol metadata survives resets; profile IDs are generation-local.
  std::unordered_map<uint64_t, CachedSymbolInfo> _persistentSymbolCache;
  std::unordered_map<uint64_t, ddc_profile_id> _currentExportLocationCache;
  std::vector<ddc_profile_id> _locationScratch;
  std::string _threadNameScratch;
  struct SampleLabels {
    ddc_profile_label processLabel{};
    ddc_profile_label uiHangTrueLabel{};
    ddc_profile_label uiHangFalseLabel{};
    ddc_profile_id threadKey = 0;
    ddc_profile_id nameKey = 0;
    ddc_profile_id viewKey = 0;
    ddc_profile_id endpointKey = 0;
    ddc_profile_id hangIdKey = 0;
  };

  SampleLabels _sampleLabels{};
  bool _labelsReady = false;
  uint32_t _currentExportId = 0;
  uint64_t _samplesSinceExport = 0;
  unsigned _resetsSinceStringClear = 0;
  std::chrono::system_clock::time_point _profileStartTime;
  std::vector<RumViewRecord> _viewRecordsBuffer;
  std::vector<RumSessionRecord> _sessionRecordsBuffer;
};
