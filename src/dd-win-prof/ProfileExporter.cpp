// Copyright 2026 Datadog, Inc. SPDX-License-Identifier: Apache-2.0
#include "ProfileExporter.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <ctime>
#include <format>
#include <sstream>

#include "Log.h"
#include "OsSpecificApi.h"
#include "ScopedHandle.h"
#include "Uuid.h"
#include "version.h"

namespace {
// TODO(PROF-16455): Tune this interval against retained memory and reinterning cost.
constexpr unsigned StringClearInterval = 10;

int64_t ToUnixTimeMs(std::chrono::system_clock::time_point t) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch())
      .count();
}

ScopedHandle CreateNewDebugFile(const std::string& path) {
  return ScopedHandle(
      ::CreateFileA(
          path.c_str(),
          GENERIC_WRITE,
          FILE_SHARE_READ,
          nullptr,
          CREATE_NEW,
          FILE_ATTRIBUTE_NORMAL,
          nullptr
      )
  );
}

bool WriteAllBytes(HANDLE file, const void* data, size_t size) {
  DWORD written = 0;
  return size <= MAXDWORD &&
         ::WriteFile(file, data, static_cast<DWORD>(size), &written, nullptr) &&
         written == size;
}

ddc_profile_status String(ddc_profile* p, std::string_view s, ddc_profile_id& id) {
  return ddc_profile_intern_string(p, {s.data(), s.size()}, &id);
}

// Interns an optional metadata string. Invalid UTF-8 (e.g. narrow Windows
// code-page paths) is omitted (id = 0) so the enclosing sample is preserved.
ddc_profile_id OptionalString(ddc_profile* p, std::string_view s) {
  if (s.empty()) return 0;
  ddc_profile_id id = 0;
  const auto status = String(p, s, id);
  if (status == DDC_PROFILE_OK) return id;
  LogOnce(
      Warn, "Omitting optional metadata string that could not be interned: ", status
  );
  return 0;
}

// Called from a catch block; logging must not throw out of ExportFinal.
void LogFinalExportException() noexcept {
  try {
    throw;
  } catch (const std::exception& ex) {
    try {
      Log::Error("Exception during final export: ", ex.what());
    } catch (...) {
    }
  } catch (...) {
    try {
      Log::Error("Non-standard exception during final export");
    } catch (...) {
    }
  }
}

// Per thread: only the thread running the callback must not wait for the lifecycle
// lock; other threads can.
thread_local bool insideProfilingCallback = false;

class ProfilingCallbackScope {
 public:
  ProfilingCallbackScope() {
    assert(!insideProfilingCallback && "profiling callbacks do not nest");
    insideProfilingCallback = true;
  }
  ~ProfilingCallbackScope() { insideProfilingCallback = false; }
  ProfilingCallbackScope(const ProfilingCallbackScope&) = delete;
  ProfilingCallbackScope& operator=(const ProfilingCallbackScope&) = delete;
};
}  // namespace

const char* ToString(FinalExportStatus status) noexcept {
  switch (status) {
    case FinalExportStatus::Delivered:
      return "delivered";
    case FinalExportStatus::NotInitialized:
      return "exporter not initialized";
    case FinalExportStatus::AlreadyFinalized:
      return "final export already attempted";
    case FinalExportStatus::ProfileBuildFailed:
      return "profile build failed";
    case FinalExportStatus::CallbackFailed:
      return "profiling data callback failed";
    case FinalExportStatus::NetworkFailed:
      return "network delivery failed";
    case FinalExportStatus::LocalWriteFailed:
      return "local pprof write failed";
    case FinalExportStatus::NotExported:
      return "no delivery sink configured";
    case FinalExportStatus::InternalError:
      return "internal error";
  }
  return "unknown";
}

bool IsExportSuccessful(FinalExportStatus status) noexcept {
  return status == FinalExportStatus::Delivered ||
         status == FinalExportStatus::LocalWriteFailed ||
         status == FinalExportStatus::NotExported;
}

bool ProfileExporter::IsInsideProfilingCallback() { return insideProfilingCallback; }

ProfileExporter::ProfileExporter(
    Configuration* config,
    std::span<const SampleValueType> types,
    IRumRecordProvider* rum,
    ProfilingDataCallback callback,
    void* callbackUserData,
    dd_win_prof::ProfileEncodingApi api
)
    : _pConfiguration(config),
      _sampleTypeDefinitions(types.begin(), types.end()),
      _profilingDataCallback(callback),
      _profilingDataCallbackUserData(callbackUserData),
      _encodingApi(api),
      _pRumRecordProvider(rum) {
  if (config) {
    auto dir = config->GetProfilesOutputDirectory();
    if (!dir.empty()) {
      fs::create_directories(dir);
      _debugPprofFileWritingEnabled = true;
      _debugPprofPrefix = (dir / "profile_").string();
    }
    _exportEnabled = config->IsExportEnabled(
        _profilingDataCallback ? ProfileDeliveryMode::Callback
                               : ProfileDeliveryMode::Http
    );
  }
}

ProfileExporter::~ProfileExporter() noexcept {
  // Never exports: only ExportFinal() delivers the final profile. Skip the
  // libdatadog exporter drop to avoid deadlocks when Cleanup was not called.
  try {
    Cleanup(true);
  } catch (...) {
    ReleaseResources(true);
  }
}

void ProfileExporter::Cleanup(bool skipExporterCleanup) {
  if (!IsInitialized()) {
    return;
  }

  Log::Debug("Starting exporter cleanup, skipExporterCleanup=", skipExporterCleanup);
  if (_state == State::Ready) {
    if (skipExporterCleanup) {
      Log::Info(
          "Final export skipped; ", _samplesSinceExport, " buffered samples dropped"
      );
    } else if (_samplesSinceExport > 0) {
      Log::Warn(
          "Exporter released without a final export; ",
          _samplesSinceExport,
          " buffered samples dropped"
      );
    }
  }
  if (skipExporterCleanup) {
    Log::Debug("Skipping exporter cleanup to avoid potential deadlocks");
  }

  ReleaseResources(skipExporterCleanup);
  _profilingDataCallback = nullptr;
  _profilingDataCallbackUserData = nullptr;
  _state = State::Released;
  Log::Debug("Exporter cleanup completed");
}

void ProfileExporter::ReleaseResources(bool skipExporterCleanup) noexcept {
  if (_httpExporter) {
    _httpExporter->Cleanup(skipExporterCleanup);
    _httpExporter.reset();
  }
  _resetsSinceStringClear = 0;
  _samplesSinceExport = 0;
  _aggregator.reset();
  _symbolication.reset();
  _persistentSymbolCache.clear();
  _currentExportLocationCache.clear();
  _sampleLabels = {};
  _labelsReady = false;
}

bool ProfileExporter::Initialize() {
  if (_state != State::Created) {
    Log::Error(
        "ProfileExporter::Initialize() called when the exporter is not in the Created "
        "state"
    );
    return false;
  }

  const auto initialize = [this] {
    if (_exportEnabled && !_profilingDataCallback && !InitializeHttpExporter()) {
      return false;
    }
    _symbolication = std::make_unique<Symbolication>();
    if (!_symbolication->Initialize(
            _pConfiguration && _pConfiguration->AreCallstacksSymbolized()
        )) {
      return false;
    }
    _aggregator = std::make_unique<dd_win_prof::PprofAggregator>(
        _sampleTypeDefinitions, _encodingApi
    );
    _resetsSinceStringClear = 0;
    if (!_aggregator->IsInitialized() || !InternSampleLabels()) {
      return false;
    }
    _profileStartTime = std::chrono::system_clock::now();
    return true;
  };

  bool initialized = false;
  try {
    initialized = initialize();
  } catch (const std::exception& e) {
    Log::Error("Profile initialization failed: ", e.what());
  } catch (...) {
    Log::Error("Non-standard exception during initialization");
  }
  if (!initialized) {
    ReleaseResources(false);
    return false;
  }
  _state = State::Ready;
  return true;
}

bool ProfileExporter::InitializeHttpExporter() {
  if (!_pConfiguration || !_pConfiguration->ValidateTransportConfig()) return false;
  const auto& c = *_pConfiguration;
  std::string endpoint = c.IsAgentless() ? c.GetSite() : c.GetAgentUrl();
  if (!c.IsAgentless() && endpoint.empty()) {
    if (c.GetAgentPort() < 1 || c.GetAgentPort() > 65535) return false;
    auto host = c.GetAgentHost();
    if (host.find(':') != std::string::npos && !host.starts_with("["))
      host = "[" + host + "]";
    endpoint = "http://" + host + ":" + std::to_string(c.GetAgentPort());
  }
  dd_win_prof::StandaloneHttpExporterConfig exporterConfig{};
  exporterConfig.endpoint = std::move(endpoint);
  exporterConfig.apiKey = c.GetApiKey();
  exporterConfig.libraryName = DLL_NAME;
  exporterConfig.libraryVersion = PROFILER_VERSION_STRING;
  exporterConfig.family = "windows";
  exporterConfig.timeoutMs = 10000;
  exporterConfig.agentless = c.IsAgentless();
  exporterConfig.stableTags = {
      {"language", "native"},
      {"runtime-id", ddprof::Uuid().to_string()},
      {"profiler_version", PROFILER_VERSION_STRING},
      {"remote_symbols", "yes"},
      {"runtime_os", "windows"}
  };
  auto add = [&](std::string key, std::string value) {
    if (!value.empty())
      exporterConfig.stableTags.emplace_back(std::move(key), std::move(value));
  };
  add("service", c.GetServiceName());
  add("env", c.GetEnvironment());
  add("version", c.GetVersion());
  add("host", c.GetHostname());
  using namespace OsSpecificApi;
  int physical = 0, logical = 0;
  if (GetCpuCores(physical, logical)) {
    add("number_of_cpu_cores", std::to_string(physical));
    add("number_of_logical_cores", std::to_string(logical));
  }
  add("cpu_vendor", GetCpuVendor());
  add("cpu_desc", GetCpuModel());
  add("cpu_arch", GetCpuArchitecture());
  std::string description, driverVersion, date, name, chip;
  uint64_t ram = 0;
  int device = 0;
  while (
      GetGpuFromRegistry(device, description, driverVersion, date, name, chip, ram)
  ) {
    const auto index = std::to_string(device++);
    if (description.empty() && name.empty()) continue;
    add("gpu_driver_desc_" + index, description);
    add("gpu_driver_version_" + index, driverVersion);
    add("gpu_driver_date_" + index, date);
    add("gpu_name_" + index, name);
    add("gpu_chip_" + index, chip);
    if (ram) add("gpu_ram_" + index, std::to_string(ram));
  }
  add("gpu_count", std::to_string(device));
  uint64_t total = 0, available = 0;
  uint32_t load = 0;
  if (GetMemoryInfo(total, available, load)) add("ram_size", std::to_string(total));
  exporterConfig.stableTags.insert(
      exporterConfig.stableTags.end(), c.GetUserTags().begin(), c.GetUserTags().end()
  );
  _httpExporter = dd_win_prof::CreateStandaloneHttpExporter(exporterConfig);
  return static_cast<bool>(_httpExporter);
}

tags ProfileExporter::BuildRumTags(
    const std::string& applicationId,
    const std::vector<std::string>& sessionIds,
    const std::vector<std::string>& viewIds
) {
  tags result;
  if (!applicationId.empty()) result.emplace_back("rum.application_id", applicationId);
  for (const auto& id : sessionIds) {
    if (!id.empty()) result.emplace_back("rum.session_id", id);
  }
  for (const auto& id : viewIds) {
    if (!id.empty()) result.emplace_back("rum.view_id", id);
  }
  return result;
}

dd_win_prof::StandaloneHttpSendResult ProfileExporter::SendHttp(
    const std::vector<uint8_t>& bytes,
    const RumExportData& rum,
    int64_t start,
    int64_t end
) {
  try {
    tags additionalTags;
    additionalTags.emplace_back("profile_seq", std::to_string(_currentExportId));
    additionalTags.emplace_back("pid", std::to_string(::GetCurrentProcessId()));
    for (auto& tag : BuildRumTags(rum.applicationId, rum.sessionIds, rum.viewIds))
      additionalTags.push_back(std::move(tag));
    dd_win_prof::StandaloneHttpProfile profile{
        bytes, start, end, rum.recordsJson, &additionalTags
    };
    return _httpExporter->Send(profile);
  } catch (const std::exception& e) {
    Log::Error("HTTP export failed: ", e.what());
  }
  return dd_win_prof::StandaloneHttpSendResult::PreSendFailed;
}

bool ProfileExporter::InternSampleLabels() {
  _labelsReady = false;
  auto* p = _aggregator->GetProfile();
  SampleLabels next{};
  ddc_profile_id key = 0, value = 0;
  if (String(p, "process_id", key) != DDC_PROFILE_OK ||
      String(p, std::to_string(::GetCurrentProcessId()), value) != DDC_PROFILE_OK)
    return false;
  next.processLabel.key = key;
  next.processLabel.str = value;
  if (String(p, "UIHang", key) != DDC_PROFILE_OK ||
      String(p, "true", next.uiHangTrueLabel.str) != DDC_PROFILE_OK ||
      String(p, "false", next.uiHangFalseLabel.str) != DDC_PROFILE_OK)
    return false;
  next.uiHangTrueLabel.key = next.uiHangFalseLabel.key = key;
  if (String(p, "thread id", next.threadKey) != DDC_PROFILE_OK ||
      String(p, "thread_name", next.nameKey) != DDC_PROFILE_OK ||
      String(p, "rum.view_id", next.viewKey) != DDC_PROFILE_OK ||
      String(p, "trace endpoint", next.endpointKey) != DDC_PROFILE_OK ||
      String(p, "hang id", next.hangIdKey) != DDC_PROFILE_OK)
    return false;
  _sampleLabels = next;
  _labelsReady = true;
  return true;
}

std::optional<ddc_profile_id> ProfileExporter::InternLocation(uint64_t address) {
  auto found = _currentExportLocationCache.find(address);
  if (found != _currentExportLocationCache.end()) return found->second;
  auto symbol = _persistentSymbolCache.find(address);
  if (symbol == _persistentSymbolCache.end()) {
    auto result = _symbolication->SymbolicateAndIntern(address);
    if (!result) return std::nullopt;
    symbol = _persistentSymbolCache.emplace(address, std::move(*result)).first;
  }
  const auto& info = symbol->second;
  auto* p = _aggregator->GetProfile();
  ddc_profile_mapping m{};
  ddc_profile_function f{};
  ddc_profile_location l{};
  m.filename = OptionalString(p, info.ModuleName);
  m.build_id = OptionalString(p, info.BuildId);
  f.name = OptionalString(p, info.FunctionName);
  f.filename = OptionalString(p, info.FileName);
  m.memory_start = info.ModuleBaseAddress;
  m.memory_limit = info.ModuleBaseAddress + info.ModuleSize;
  if ((m.filename || m.build_id) &&
      ddc_profile_intern_mapping(p, &m, &l.mapping) != DDC_PROFILE_OK) {
    LogOnce(Warn, "Omitting mapping that could not be interned for location");
    l.mapping = 0;
  }
  f.system_name = f.name;
  if (ddc_profile_intern_function(p, &f, &l.function) != DDC_PROFILE_OK)
    return std::nullopt;
  // Preserve the existing Windows module-relative location-address convention.
  l.address = info.ModuleBaseAddress ? address - info.ModuleBaseAddress : address;
  l.line = info.lineNumber;
  ddc_profile_id id = 0;
  if (ddc_profile_intern_location(p, &l, &id) != DDC_PROFILE_OK) return std::nullopt;
  _currentExportLocationCache.emplace(address, id);
  return id;
}

std::optional<ddc_profile_id> ProfileExporter::CreateLabelSet(
    const std::shared_ptr<ThreadInfo>& thread,
    const RumViewContext& view,
    UiHangSampleKind uiHangKind,
    uint64_t hangId
) {
  auto* p = _aggregator->GetProfile();
  std::array<ddc_profile_label, 7> labels{};
  size_t count = 0;
  auto addOptionalStr = [&](ddc_profile_id key, const std::string& value) {
    const ddc_profile_id id = OptionalString(p, value);
    if (id != 0) {
      labels[count].key = key;
      labels[count++].str = id;
    }
  };
  labels[count++] = _sampleLabels.processLabel;
  if (uiHangKind == UiHangSampleKind::Detected)
    labels[count++] = _sampleLabels.uiHangTrueLabel;
  else if (uiHangKind == UiHangSampleKind::Recovered)
    labels[count++] = _sampleLabels.uiHangFalseLabel;
  if (hangId != 0) {
    labels[count].key = _sampleLabels.hangIdKey;
    labels[count].is_numeric = 1;
    labels[count++].num = static_cast<int64_t>(hangId);
  }
  if (thread) {
    labels[count].key = _sampleLabels.threadKey;
    labels[count].is_numeric = 1;
    labels[count++].num = thread->GetThreadId();
    if (thread->GetThreadName(_threadNameScratch))
      addOptionalStr(_sampleLabels.nameKey, _threadNameScratch);
  }
  if (!view.view_id.empty()) {
    addOptionalStr(_sampleLabels.viewKey, view.view_id);
    if (!view.view_name.empty())
      addOptionalStr(_sampleLabels.endpointKey, view.view_name);
  }
  ddc_profile_id id = 0;
  if (ddc_profile_intern_labels(p, labels.data(), count, &id) != DDC_PROFILE_OK)
    return std::nullopt;
  return id;
}

bool ProfileExporter::Add(std::shared_ptr<Sample> const& sample) {
  if (_state != State::Ready || !_labelsReady || !sample) return false;
  _locationScratch.clear();
  for (auto address : sample->GetFrames()) {
    auto id = InternLocation(address);
    if (!id) return false;
    _locationScratch.push_back(*id);
  }
  auto labels = CreateLabelSet(
      sample->GetThreadInfo(),
      sample->GetRumViewContext(),
      sample->GetUiHangSampleKind(),
      sample->GetHangId()
  );
  if (!labels ||
      !_aggregator->AddSample(
          _locationScratch, sample->GetValues(), sample->GetTimestamp().count(), *labels
      )) {
    return false;
  }
  ++_samplesSinceExport;
  return true;
}

bool ProfileExporter::DeliverProfilingData(const ProfilingData& data) {
  ProfilingCallbackScope callbackScope;
  try {
    _profilingDataCallback(&data, _profilingDataCallbackUserData);
    return true;
  } catch (const std::exception& e) {
    Log::Error("Profiling callback threw: ", e.what());
  } catch (...) {
    Log::Error("Profiling callback threw");
  }
  return false;
}

bool ProfileExporter::ReportError(ProfilingErrorCode code, bool last) {
  if (_profilingDataCallback) {
    ProfilingData data{};
    data.struct_size = sizeof(data);
    data.result = static_cast<uint32_t>(code);
    data.is_last = last ? 1 : 0;
    DeliverProfilingData(data);
  }
  return false;
}

bool ProfileExporter::Export() {
  if (_state != State::Ready) {
    Log::Error("ProfileExporter::Export() called but exporter is not ready");
    return false;
  }

  const auto effectiveEnd =
      std::max(_profileStartTime, std::chrono::system_clock::now());
  const int64_t startMs = ToUnixTimeMs(_profileStartTime);
  const int64_t endMs = ToUnixTimeMs(effectiveEnd);
  const auto status = ExportCurrentProfile(false, startMs, endMs);
  // Reset even after failed delivery so the next export can recover.
  const bool prepared = FinishExport(effectiveEnd, false);
  return IsExportSuccessful(status) && prepared;
}

FinalExportStatus ProfileExporter::ExportFinal() noexcept {
  if (_state == State::Finalized) {
    return FinalExportStatus::AlreadyFinalized;
  }
  if (_state != State::Ready) {
    return FinalExportStatus::NotInitialized;
  }

  // Seal before attempting so that no failure, including an exception, can lead to
  // a second final delivery.
  _state = State::Finalized;
  auto status = FinalExportStatus::InternalError;
  FinalProgress progress;
  try {
    const auto effectiveEnd =
        std::max(_profileStartTime, std::chrono::system_clock::now());
    const int64_t startMs = ToUnixTimeMs(_profileStartTime);
    const int64_t endMs = ToUnixTimeMs(effectiveEnd);
    status = ExportCurrentProfile(true, startMs, endMs, &progress);
  } catch (...) {
    LogFinalExportException();
    if (progress.delivered) {
      status = FinalExportStatus::Delivered;
    } else if (_profilingDataCallback && !progress.callbackNotified) {
      try {
        ReportError(ProfilingErrorCode::InternalError, true);
      } catch (...) {
      }
    }
  }
  // The profile is not reset: nothing can be added or exported after this point,
  // and its storage is released by Cleanup or destruction.
  ++_currentExportId;
  _samplesSinceExport = 0;
  return status;
}

FinalExportStatus ProfileExporter::ExportCurrentProfile(
    bool lastCall, int64_t startMs, int64_t endMs, FinalProgress* progress
) {
  const auto markCallbackNotified = [&] {
    if (progress != nullptr && _profilingDataCallback) {
      progress->callbackNotified = true;
    }
  };
  const auto reportError = [&](ProfilingErrorCode code) {
    markCallbackNotified();
    ReportError(code, lastCall);
  };
  const auto markDelivered = [&] {
    if (progress != nullptr) {
      progress->delivered = true;
    }
  };

  RumExportData rum;
  const auto takeRumRecords = [&] {
    if (_profilingDataCallback) {
      DiscardRumRecords();
    } else {
      rum = CollectRumRecords();
    }
  };
  // The final attempt owns the RUM records completed so far even if the profile
  // cannot be built; otherwise they would be sent by the next session.
  if (lastCall || _profilingDataCallback) {
    takeRumRecords();
  }

  std::vector<uint8_t> bytes;
  if (!_aggregator->Serialize(startMs, endMs, bytes)) {
    reportError(ProfilingErrorCode::SerializationFailed);
    return FinalExportStatus::ProfileBuildFailed;
  }
  if (!lastCall && !_profilingDataCallback) {
    takeRumRecords();
  }

  const bool localWritten = WriteDebugFiles(bytes, rum.recordsJson, endMs);
  Log::Info(
      "C profile #",
      _currentExportId,
      lastCall ? " final, compressed bytes: " : ", compressed bytes: ",
      bytes.size(),
      ", symbol cache entries: ",
      _persistentSymbolCache.size()
  );

  if (_profilingDataCallback) {
    markCallbackNotified();
    ProfilingData data{};
    data.struct_size = sizeof(data);
    data.pprof_bytes = bytes.empty() ? nullptr : bytes.data();
    data.pprof_size = bytes.size();
    data.start_unix_time_ms = startMs;
    data.end_unix_time_ms = endMs;
    data.is_last = lastCall ? 1 : 0;
    if (!DeliverProfilingData(data)) {
      return FinalExportStatus::CallbackFailed;
    }
    markDelivered();
  } else if (_httpExporter) {
    switch (SendHttp(bytes, rum, startMs, endMs)) {
      case dd_win_prof::StandaloneHttpSendResult::Accepted:
        markDelivered();
        break;
      case dd_win_prof::StandaloneHttpSendResult::PreSendFailed:
        Log::Error("Failed to export profile to backend");
        return FinalExportStatus::ProfileBuildFailed;
      case dd_win_prof::StandaloneHttpSendResult::Rejected:
      case dd_win_prof::StandaloneHttpSendResult::TransportError:
        Log::Error("Failed to export profile to backend");
        return FinalExportStatus::NetworkFailed;
    }
  } else {
    return localWritten ? FinalExportStatus::NotExported
                        : FinalExportStatus::LocalWriteFailed;
  }

  return localWritten ? FinalExportStatus::Delivered
                      : FinalExportStatus::LocalWriteFailed;
}

bool ProfileExporter::FinishExport(
    std::chrono::system_clock::time_point end, bool lastCall
) {
  bool success = true;
  if (!_aggregator->Reset()) {
    success = ReportError(ProfilingErrorCode::ProfileResetFailed, lastCall);
  } else {
    if (_resetsSinceStringClear < StringClearInterval) ++_resetsSinceStringClear;
    if (_resetsSinceStringClear == StringClearInterval) {
      if (_aggregator->ClearStrings()) {
        _resetsSinceStringClear = 0;
      } else {
        Log::Error("C profile string clearing failed");
        success = ReportError(ProfilingErrorCode::ProfileResetFailed, lastCall);
      }
    }
  }
  if (_currentExportLocationCache.size() > 10000) {
    decltype(_currentExportLocationCache)().swap(_currentExportLocationCache);
  } else {
    _currentExportLocationCache.clear();
  }
  if (!InternSampleLabels())
    success = ReportError(ProfilingErrorCode::SampleLabelsUnavailable, lastCall);
  _profileStartTime = end;
  _samplesSinceExport = 0;
  ++_currentExportId;
  if (_currentExportId % 100 == 0 && _persistentSymbolCache.size() > 10000) {
    Log::Warn(
        "Persistent symbol cache size (",
        _persistentSymbolCache.size(),
        ") exceeds threshold"
    );
  }
  if (_locationScratch.capacity() > 4096)
    std::vector<ddc_profile_id>().swap(_locationScratch);
  return success;
}

ProfileExporter::RumExportData ProfileExporter::CollectRumRecords() {
  RumExportData rum;
  if (!_pRumRecordProvider) return rum;
  _pRumRecordProvider->ConsumeViewRecords(_viewRecordsBuffer);
  _pRumRecordProvider->ConsumeSessionRecords(_sessionRecordsBuffer);
  // A record exists only once the write-once ID is set: read it after draining.
  rum.applicationId = _pRumRecordProvider->GetApplicationId();
  if (_viewRecordsBuffer.empty() && _sessionRecordsBuffer.empty()) {
    return rum;
  }
  rum.recordsJson =
      SerializeRumRecordsToJson(_viewRecordsBuffer, _sessionRecordsBuffer);
  rum.sessionIds.reserve(_sessionRecordsBuffer.size());
  for (const auto& record : _sessionRecordsBuffer)
    rum.sessionIds.push_back(record.session_id);
  rum.viewIds.reserve(_viewRecordsBuffer.size());
  for (const auto& record : _viewRecordsBuffer) rum.viewIds.push_back(record.view_id);
  _viewRecordsBuffer.clear();
  _sessionRecordsBuffer.clear();
  return rum;
}

void ProfileExporter::DiscardRumRecords() {
  if (!_pRumRecordProvider) return;
  _pRumRecordProvider->ConsumeViewRecords(_viewRecordsBuffer);
  _pRumRecordProvider->ConsumeSessionRecords(_sessionRecordsBuffer);
  _viewRecordsBuffer.clear();
  _sessionRecordsBuffer.clear();
}

bool ProfileExporter::WriteDebugFiles(
    const std::vector<uint8_t>& bytes, const std::string& rum, int64_t endMs
) {
  if (!_debugPprofFileWritingEnabled || _debugPprofPrefix.empty()) return true;

  const std::time_t seconds = endMs / 1000;
  std::tm utc{};
  char stamp[32];
  if (gmtime_s(&utc, &seconds) != 0 ||
      !std::strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &utc)) {
    Log::Error("Invalid timestamp for debug profile");
    return false;
  }
  const auto timestampPrefix =
      std::format("{}{}_{:03}", _debugPprofPrefix, stamp, endMs % 1000);
  for (uint32_t collision = 0;; ++collision) {
    const auto exportPathPrefix = std::format("{}_{:010}", timestampPrefix, collision);
    // A user may have moved just the pprof and left its companion behind.
    const auto rumPath = exportPathPrefix + ".rum-views.json";
    if (::GetFileAttributesA(rumPath.c_str()) != INVALID_FILE_ATTRIBUTES) continue;

    // Reserve the shared prefix across processes and sessions.
    const auto profilePath = exportPathPrefix + ".zstd.pprof";
    auto profile = CreateNewDebugFile(profilePath);
    if (!profile.IsValid()) {
      auto error = ::GetLastError();
      if (error == ERROR_FILE_EXISTS) continue;
      Log::Error("Cannot create debug pprof file ", profilePath, ": ", error);
      return false;
    }
    if (!WriteAllBytes(profile, bytes.data(), bytes.size())) {
      Log::Error("Failed to write debug pprof file ", profilePath);
      return false;
    }
    Log::Info(
        "Successfully wrote ", bytes.size(), " bytes to pprof file ", profilePath
    );
    if (!rum.empty()) {
      auto metadata = CreateNewDebugFile(rumPath);
      if (!metadata.IsValid() || !WriteAllBytes(metadata, rum.data(), rum.size())) {
        Log::Error("Failed to write RUM records file ", rumPath);
        return false;
      }
    }
    return true;
  }
}

void ProfileExporter::EscapeJsonString(std::ostream& out, const std::string& s) {
  for (char c : s) {
    switch (c) {
      case '"':
        out << "\\\"";
        break;
      case '\\':
        out << "\\\\";
        break;
      case '\b':
        out << "\\b";
        break;
      case '\f':
        out << "\\f";
        break;
      case '\n':
        out << "\\n";
        break;
      case '\r':
        out << "\\r";
        break;
      case '\t':
        out << "\\t";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
          out << buf;
        } else {
          out << c;
        }
        break;
    }
  }
}

std::string ProfileExporter::SerializeRumRecordsToJson(
    const std::vector<RumViewRecord>& viewRecords,
    const std::vector<RumSessionRecord>& sessionRecords
) {
  std::ostringstream ss;
  ss << "{\"views\":[";
  for (size_t i = 0; i < viewRecords.size(); ++i) {
    if (i > 0) ss << ',';
    ss << "{\"startClocks\":{\"relative\":0,\"timeStamp\":"
       << viewRecords[i].timestamp_ms << "},\"duration\":" << viewRecords[i].duration_ms
       << ",\"viewId\":\"";
    EscapeJsonString(ss, viewRecords[i].view_id);
    ss << "\",\"viewName\":\"";
    EscapeJsonString(ss, viewRecords[i].view_name);
    ss << "\",\"vitals\":{\"cpuTimeNs\":"
       << viewRecords[i].vitals_ns[static_cast<size_t>(ViewVitalKind::CpuTime)]
       << ",\"waitTimeNs\":"
       << viewRecords[i].vitals_ns[static_cast<size_t>(ViewVitalKind::WaitTime)]
       << "}}";
  }
  ss << "],\"sessions\":[";
  for (size_t i = 0; i < sessionRecords.size(); ++i) {
    if (i > 0) ss << ',';
    ss << "{\"startClocks\":{\"relative\":0,\"timeStamp\":"
       << sessionRecords[i].timestamp_ms
       << "},\"duration\":" << sessionRecords[i].duration_ms << ",\"sessionId\":\"";
    EscapeJsonString(ss, sessionRecords[i].session_id);
    ss << "\"}";
  }
  ss << "]}";
  return ss.str();
}
