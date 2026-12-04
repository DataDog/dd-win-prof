// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#pragma once

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

#include "Configuration.h"
#include "PprofAggregator.h"
#include "ProfilingErrorCode.h"
#include "RumContext.h"
#include "Sample.h"
#include "Symbolication.h"
#include "datadog/profiling.h"
#include "internal/dd-win-rum-private.h"
#include "pch.h"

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
// Buffer rule: the final attempt consumes the samples aggregated so far and the RUM
// records it read, whatever its outcome. After it, Add and Export are rejected, so a
// failed final profile is dropped rather than retried, and nothing it held can reach
// another exporter. Each profiling session owns a separate exporter. A transient
// network error on the final attempt therefore drops the final profile; this is
// intended so that the final profile is sent at most once.
//
// RUM: the exporter keeps no RUM state between exports. Each HTTP export reads the
// application ID and consumes the completed records from its provider; callback exports
// discard the records.
//
// Not thread-safe: callers must serialize Initialize, Add, Export, ExportFinal and
// Cleanup. SamplesCollector does so with its export lock, and Profiler calls Cleanup
// only after the collector threads are joined.
class ProfileExporter : public IProfileExporter {
 public:
  ProfileExporter(
      Configuration* pConfiguration,
      std::span<const SampleValueType> sampleTypeDefinitions,
      IRumRecordProvider* pRumRecordProvider = nullptr,
      ProfilingDataCallback callback = nullptr,
      void* callbackUserData = nullptr,
      dd_win_prof::ProfileEncodingApi encodingApi = {}
  );
  ~ProfileExporter() noexcept override;
  ProfileExporter(const ProfileExporter&) = delete;
  ProfileExporter& operator=(const ProfileExporter&) = delete;

  // Commits state only when every step succeeds. A failure releases partial state,
  // so the exporter can be retried or destroyed.
  bool Initialize() override;
  bool Add(std::shared_ptr<Sample> const& sample) override;
  // Periodic export: returns false when the profile could not be built or delivered.
  // The profile is reset either way, so the next export can recover.
  bool Export() override;
  // The only final export path.
  FinalExportStatus ExportFinal() noexcept override;
  // Explicit cleanup with option to skip exporter cleanup
  void Cleanup(bool skipExporterCleanup = false) override;

  // True between a successful Initialize and Cleanup, including after ExportFinal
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

  // JSON serialization for RUM records.
  //
  // In HTTP mode, the resulting JSON is used two ways:
  //   1. Optionally written locally as a `.rum-views.json` debug file when
  //      pprof file writing is enabled.
  //   2. Passed to libdatadog through the `optional_internal_metadata_json`
  //      parameter of `ddog_prof_Exporter_send_blocking`, where it ends up
  //      embedded in the `internal` field of the profile's `event.json`.
  //
  // Public so unit tests can exercise it directly; not intended for external use.
  static std::string SerializeRumRecordsToJson(
      const std::vector<RumViewRecord>& viewRecords,
      const std::vector<RumSessionRecord>& sessionRecords
  );
  static void EscapeJsonString(std::ostream& out, const std::string& s);

  // Write Zstd-compressed pprof files for debugging; disabled by default.
  // Filenames use the .zstd.pprof suffix.
  void SetDebugPprofFileWritingEnabled(bool enabled) {
    _debugPprofFileWritingEnabled = enabled;
  }
  bool IsDebugPprofFileWritingEnabled() const { return _debugPprofFileWritingEnabled; }
  void SetDebugPprofPrefix(const std::string& prefix) { _debugPprofPrefix = prefix; }
  const std::string& GetDebugPprofPrefix() const { return _debugPprofPrefix; }

  // Export tags (stable metadata set at export time)
  bool PrepareStableTags(ddog_Vec_Tag& tags);
  bool AddSingleTag(ddog_Vec_Tag& tags, std::string_view key, std::string_view value);

  // Export functionality
  bool InitializeExporter();
  bool CreateExporterEndpoint(ddog_prof_Endpoint& endpoint);
  bool BuildExportUrl();
  enum class HttpSendResult { Accepted, Rejected, TransportError, PreSendFailed };
  HttpSendResult ExportProfile(
      const ddog_prof_EncodedProfile* encodedProfile,
      uint32_t profileSeq,
      const RumExportData& rum = {}
  );
  bool PrepareAdditionalTags(
      ddog_Vec_Tag& tags, uint32_t profileSeq, const RumExportData& rum = {}
  );

  // Kept separate for testing because ddog_Tag is opaque.
  static std::vector<std::pair<std::string, std::string>> BuildRumTags(
      const std::string& applicationId,
      const std::vector<std::string>& sessionIds,
      const std::vector<std::string>& viewIds = {}
  );
  void LogExportResponse(uint16_t responseCode);
  void CleanupExporter();

 private:
  struct EncodedProfileDeleter {
    void operator()(ddog_prof_EncodedProfile* profile) const;
  };
  using EncodedProfilePtr =
      std::unique_ptr<ddog_prof_EncodedProfile, EncodedProfileDeleter>;

  enum class State { Created, Ready, Finalized, Released };

  // Lets ExportFinal tell, after an exception, whether the profile already reached
  // its sink and whether the callback already received an is_last notification.
  struct FinalProgress {
    bool delivered = false;
    bool callbackNotified = false;
  };

  void ReleaseResources(bool skipExporterCleanup) noexcept;
  FinalExportStatus ExportCurrentProfile(
      bool lastCall,
      int64_t startUnixTimeMs,
      int64_t endUnixTimeMs,
      FinalProgress* progress = nullptr
  );
  RumExportData CollectRumRecords();
  void DiscardRumRecords();
  bool WriteDebugFiles(
      const ddog_prof_EncodedProfile* profile,
      const std::string& rumRecordsJson,
      int64_t endUnixTimeMs
  );
  bool DeliverProfileToCallback(
      const ddog_ByteSlice& bytes,
      int64_t startUnixTimeMs,
      int64_t endUnixTimeMs,
      bool lastCall
  );
  bool DeliverProfilingData(const ProfilingData& data);
  bool ReportError(ProfilingErrorCode code, bool lastCall);
  void LogExport(bool lastCall, int64_t durationMs, size_t profileSize) const;
  bool FinishExport(std::chrono::system_clock::time_point end, bool lastCall);

  // Helper methods for location/function/mapping management
  std::optional<ddog_prof_LocationId> InternLocation(uint64_t address);
  std::optional<ddog_prof_FunctionId> InternFunction(
      const CachedSymbolInfo& symbolInfo, ddog_prof_Profile* profile
  );
  std::optional<ddog_prof_MappingId> InternMapping(
      const CachedSymbolInfo& symbolInfo, ddog_prof_Profile* profile
  );

  // Sample labels (per-sample metadata that gets interned)
  struct SampleLabels {
    ddog_prof_LabelId processIdLabelId;
    ddog_prof_StringId processIdValueId;
    ddog_prof_StringId threadIdKeyId;    // String ID for thread_id key (used to create
                                         // numeric labels per thread)
    ddog_prof_StringId threadNameKeyId;  // String ID for thread_name key
    ddog_prof_StringId rumViewIdKeyId;   // String ID for "rum.view_id" key
    ddog_prof_StringId traceEndpointKeyId;  // String ID for "trace endpoint" key
    ddog_prof_StringId hangIdKeyId;
    ddog_prof_LabelId uiHangTrueLabelId;   // Complete "UIHang=true" label
    ddog_prof_LabelId uiHangFalseLabelId;  // Complete "UIHang=false" label
  };

  bool InternSampleLabels(SampleLabels& labels);
  ddog_prof_LabelSetId CreateLabelSet(
      const SampleLabels& labels,
      std::shared_ptr<ThreadInfo> threadInfo,
      const RumViewContext& rumView,
      UiHangSampleKind uiHangKind,
      uint64_t hangId
  );

  // Debug file writing methods
  bool WritePprofFile(const ddog_prof_EncodedProfile* encodedProfile);
  bool WriteRumRecordsFile(const std::string& json, const ddog_Timespec& startTime);
  bool CreatePprofFile(const ddog_Timespec& startTime, int* fd);
  bool WriteProfileToFile(const ddog_prof_EncodedProfile* encodedProfile, int fd);

  // System information helpers
  uint32_t GetCurrentProcessId();

  // Tag key constants (for stable export tags)
  static constexpr const char* TAG_RUNTIME_ID = "runtime-id";
  static constexpr const char* TAG_PROFILE_SEQ = "profile_seq";
  static constexpr const char* TAG_REMOTE_SYMBOLS = "remote_symbols";
  static constexpr const char* TAG_RUNTIME_OS = "runtime_os";
  static constexpr const char* TAG_CPU_CORES_COUNT = "number_of_cpu_cores";
  static constexpr const char* TAG_CPU_LOGICAL_CORES_COUNT = "number_of_logical_cores";
  static constexpr const char* TAG_CPU_VENDOR = "cpu_vendor";
  static constexpr const char* TAG_CPU_DESC = "cpu_desc";
  static constexpr const char* TAG_CPU_ARCH = "cpu_arch";
  // GPU specific tags (for as many as GPUs)
  static constexpr const char* TAG_GPU_COUNT = "gpu_count";
  static constexpr const char* TAG_GPU_DRIVER_DESC_PREFIX = "gpu_driver_desc_";
  static constexpr const char* TAG_GPU_DRIVER_VERSION_PREFIX = "gpu_driver_version_";
  static constexpr const char* TAG_GPU_DRIVER_DATE_PREFIX = "gpu_driver_date_";
  static constexpr const char* TAG_GPU_NAME_PREFIX = "gpu_name_";
  static constexpr const char* TAG_GPU_CHIP_PREFIX = "gpu_chip_";
  static constexpr const char* TAG_GPU_RAM_PREFIX = "gpu_ram_";

  // Tag cardinality is not a concern here: emit all session and view IDs.
  static constexpr const char* TAG_RUM_APPLICATION_ID = "rum.application_id";
  static constexpr const char* TAG_RUM_SESSION_ID = "rum.session_id";
  static constexpr const char* TAG_RUM_VIEW_ID = "rum.view_id";

  // TODO: how to define metrics? With tags? With separate json file?
  static constexpr const char* TAG_RAM_SIZE = "ram_size";
  static constexpr const char* TAG_RAM_AVAIL = "ram_available";
  static constexpr const char* TAG_RAM_LOAD = "ram_load";

  // Label key constants (for per-sample labels)
  static constexpr const char* LABEL_PROCESS_ID = "process_id";
  static constexpr const char* LABEL_THREAD_ID = "thread id";
  static constexpr const char* LABEL_THREAD_NAME = "thread_name";
  static constexpr const char* LABEL_RUM_VIEW_ID = "rum.view_id";
  static constexpr const char* LABEL_TRACE_ENDPOINT = "trace endpoint";
  static constexpr const char* LABEL_HANG_ID = "hang id";
  static constexpr const char* LABEL_UI_HANG = "UIHang";
  static constexpr const char* LABEL_UI_HANG_TRUE_VALUE = "true";
  static constexpr const char* LABEL_UI_HANG_FALSE_VALUE = "false";

  // Cache management
  void ClearCaches();
  void CleanupUnusedCacheEntries(uint32_t currentExportId);
  void OnExportStart();  // New method to manage cache lifecycle

  // Utility methods
  std::string ComputeRuntimeId();

  // Configuration and state
  std::string _kProfilerVersion;
  std::string _kProfilerUserAgent;
  Configuration* _pConfiguration;
  std::vector<SampleValueType> _sampleTypeDefinitions;
  std::string _runtimeId;
  uint32_t _processId;
  State _state;

  // Debug pprof file writing configuration
  bool _debugPprofFileWritingEnabled;
  std::string _debugPprofPrefix;

  // Export configuration and state
  bool _exportEnabled;
  ProfilingDataCallback _profilingDataCallback;
  void* _profilingDataCallbackUserData;
  ddog_prof_ProfileExporter _exporter;  // Value type, not pointer
  std::string _exportUrl;
  std::string _apiKey;
  bool _agentMode;              // true for agent, false for agentless
  uint32_t _consecutiveErrors;  // consecutive transport errors, for logs
  static constexpr int EXPORT_TIMEOUT_MS = 10000;

  // libdatadog components
  dd_win_prof::ProfileEncodingApi _encodingApi;
  ddog_prof_ManagedStringStorage _stringStorage{};
  bool _hasStringStorage = false;
  std::unique_ptr<Symbolication> _symbolication;
  std::unique_ptr<dd_win_prof::PprofAggregator> _aggregator;

  // Cache structures
  struct LocationCacheEntry {
    ddog_prof_LocationId locationId;
    uint32_t lastUsedExportId;
  };

  // Persistent cache - keeps expensive symbolication results across exports
  std::unordered_map<uint64_t, CachedSymbolInfo> _persistentSymbolCache;

  // Per-export cache - cleared on each export since location IDs become invalid after
  // profile reset
  std::unordered_map<uint64_t, ddog_prof_LocationId> _currentExportLocationCache;

  // Mapping cache - maps module identifier to mapping ID (cleared per export like
  // locations) Key: hash of (ModuleNameId, BuildIdId) for uniqueness
  std::unordered_map<uint64_t, ddog_prof_MappingId> _currentExportMappingCache;

  // Export tracking
  uint32_t _currentExportId;
  uint64_t _samplesSinceExport = 0;
  std::chrono::time_point<std::chrono::system_clock> _profileStartTime;

  // number of sent profiles before cleaning up caches
  static constexpr uint32_t CACHE_CLEANUP_THRESHOLD = 100;

  // Interned sample labels (reused across samples)
  SampleLabels _sampleLabels;

  // Process-scoped RUM state (not owned; outlives the exporter) and reusable swap
  // buffers
  IRumRecordProvider* _pRumRecordProvider;
  std::vector<RumViewRecord> _viewRecordsBuffer;
  std::vector<RumSessionRecord> _sessionRecordsBuffer;
};
