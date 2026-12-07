// Copyright 2026 Datadog, Inc. SPDX-License-Identifier: Apache-2.0
#include <string>
#include <string_view>

#include "Log.h"
#include "StandaloneHttpExporter.h"
#include "datadog/common.h"
#include "datadog/profiling.h"

namespace dd_win_prof {
namespace {

ddog_CharSlice ToCharSlice(std::string_view s) {
  return {s.empty() ? nullptr : s.data(), s.size()};
}

ddog_Timespec ToTimespec(int64_t unixTimeMs) {
  int64_t seconds = unixTimeMs / 1000;
  int64_t remainderMs = unixTimeMs % 1000;
  if (remainderMs < 0) {
    remainderMs += 1000;
    seconds -= 1;
  }
  return {seconds, static_cast<uint32_t>(remainderMs * 1'000'000)};
}

std::string ConsumeError(ddog_Error& error) {
  std::string message;
  if (error.message.ptr != nullptr && error.message.len > 0) {
    message.assign(reinterpret_cast<const char*>(error.message.ptr), error.message.len);
  }
  ddog_Error_drop(&error);
  return message;
}

bool AppendTags(ddog_Vec_Tag& target, const tags& source) {
  for (const auto& [key, value] : source) {
    auto res = ddog_Vec_Tag_push(&target, ToCharSlice(key), ToCharSlice(value));
    if (res.tag != DDOG_VEC_TAG_PUSH_RESULT_OK) {
      Log::Error(
          "Failed to append libdatadog tag '", key, "': ", ConsumeError(res.err)
      );
      return false;
    }
  }
  return true;
}

void LogExportResponse(uint16_t status) {
  if (status >= 200 && status < 300) {
    if (status != 200 && status != 202) {
      Log::Warn("Unexpected success code: ", status);
    }
    return;
  }
  switch (status) {
    case 504:
      Log::Warn("Timeout (504), dropping profile");
      break;
    case 403:
      Log::Error("Forbidden (403), check API key");
      break;
    case 404:
      Log::Error("Not found (404), profiles not accepted");
      break;
    default:
      Log::Warn("HTTP error ", status, ", dropping profile");
      break;
  }
}

class LibDatadogStandaloneHttpExporter final : public StandaloneHttpExporter {
 public:
  LibDatadogStandaloneHttpExporter(
      ddog_prof_ProfileExporter exporter, std::string endpoint, bool agentless
  )
      : _exporter(exporter), _endpoint(std::move(endpoint)), _agentless(agentless) {}

  ~LibDatadogStandaloneHttpExporter() override {
    if (_exporter.inner != nullptr) {
      // Skip Rust exporter teardown in destructor to avoid potential deadlocks
      // during DLL unload when explicit Cleanup(false) was not called.
      Cleanup(true);
    }
  }

  StandaloneHttpSendResult Send(const StandaloneHttpProfile& profile) override {
    if (_exporter.inner == nullptr) {
      Log::Error("Standalone HTTP exporter is not initialized");
      return StandaloneHttpSendResult::PreSendFailed;
    }

    ddog_ByteSlice byteSlice{
        profile.bytes.empty() ? nullptr : profile.bytes.data(), profile.bytes.size()
    };
    auto encodedResult = ddog_prof_EncodedProfile_from_bytes(
        byteSlice,
        ToTimespec(profile.startUnixTimeMs),
        ToTimespec(profile.endUnixTimeMs)
    );
    if (encodedResult.tag !=
        DDOG_PROF_ENCODED_PROFILE_RESULT_OK_HANDLE_ENCODED_PROFILE) {
      Log::Error(
          "Failed to wrap encoded profile bytes for libdatadog export: ",
          ConsumeError(encodedResult.err)
      );
      return StandaloneHttpSendResult::PreSendFailed;
    }

    ddog_prof_EncodedProfile encoded = encodedResult.ok;
    struct EncodedGuard {
      ddog_prof_EncodedProfile* handle;
      ~EncodedGuard() {
        if (handle && handle->inner != nullptr) {
          ddog_prof_EncodedProfile_drop(handle);
        }
      }
    } encodedGuard{&encoded};

    ddog_Vec_Tag additionalTags = ddog_Vec_Tag_new();
    struct TagsGuard {
      ddog_Vec_Tag* vec;
      ~TagsGuard() {
        if (vec) {
          ddog_Vec_Tag_drop(*vec);
        }
      }
    } tagsGuard{&additionalTags};

    if (profile.additionalTags != nullptr &&
        !AppendTags(additionalTags, *profile.additionalTags)) {
      return StandaloneHttpSendResult::PreSendFailed;
    }

    ddog_CharSlice internalMetadataSlice{};
    const ddog_CharSlice* internalMetadataPtr = nullptr;
    if (!profile.internalMetadataJson.empty()) {
      internalMetadataSlice = ToCharSlice(profile.internalMetadataJson);
      internalMetadataPtr = &internalMetadataSlice;
    }

    // send_blocking takes ownership of `encoded`, including on transport error.
    auto sendResult = ddog_prof_Exporter_send_blocking(
        &_exporter,
        &encoded,
        ddog_prof_Exporter_Slice_File_empty(),
        &additionalTags,
        nullptr,
        internalMetadataPtr,
        nullptr,
        nullptr
    );

    if (sendResult.tag == DDOG_PROF_RESULT_HTTP_STATUS_ERR_HTTP_STATUS) {
      ++_consecutiveErrors;
      Log::Error(
          "Send profile failed: ",
          ConsumeError(sendResult.err),
          " (consecutive errors: ",
          _consecutiveErrors,
          ", endpoint: ",
          _endpoint,
          ")"
      );
      return StandaloneHttpSendResult::TransportError;
    }

    _consecutiveErrors = 0;
    const uint16_t status = sendResult.ok.code;
    const bool accepted = status >= 200 && status < 300;
    // The send outcome is decided: a logging failure must not turn it into an error.
    try {
      Log::Info(
          "Successfully sent profile, HTTP ",
          status,
          " (size: ",
          profile.bytes.size(),
          " bytes)"
      );
      LogExportResponse(status);
    } catch (...) {
    }
    return accepted ? StandaloneHttpSendResult::Accepted
                    : StandaloneHttpSendResult::Rejected;
  }

  void Cleanup(bool skipExporterCleanup) noexcept override {
    if (_exporter.inner != nullptr) {
      if (!skipExporterCleanup) {
        ddog_prof_Exporter_drop(&_exporter);
      }
      _exporter.inner = nullptr;
    }
    _consecutiveErrors = 0;
  }

 private:
  ddog_prof_ProfileExporter _exporter{};
  std::string _endpoint;
  bool _agentless = false;
  unsigned _consecutiveErrors = 0;
};

}  // namespace

std::unique_ptr<StandaloneHttpExporter> CreateStandaloneHttpExporter(
    const StandaloneHttpExporterConfig& config
) {
  if (config.endpoint.empty()) {
    Log::Error("Standalone HTTP exporter requires a non-empty endpoint");
    return nullptr;
  }
  if (config.agentless && config.apiKey.empty()) {
    Log::Error("Missing API key for agentless standalone HTTP export");
    return nullptr;
  }

  ddog_prof_Endpoint endpoint =
      config.agentless ? ddog_prof_Endpoint_agentless(
                             ToCharSlice(config.endpoint),
                             ToCharSlice(config.apiKey),
                             config.timeoutMs,
                             false
                         )
                       : ddog_prof_Endpoint_agent(
                             ToCharSlice(config.endpoint), config.timeoutMs, false
                         );

  ddog_Vec_Tag stableTags = ddog_Vec_Tag_new();
  if (!AppendTags(stableTags, config.stableTags)) {
    ddog_Vec_Tag_drop(stableTags);
    return nullptr;
  }

  auto result = ddog_prof_Exporter_new(
      ToCharSlice(config.libraryName),
      ToCharSlice(config.libraryVersion),
      ToCharSlice(config.family),
      &stableTags,
      endpoint
  );
  ddog_Vec_Tag_drop(stableTags);

  if (result.tag != DDOG_PROF_PROFILE_EXPORTER_RESULT_OK_HANDLE_PROFILE_EXPORTER) {
    Log::Error(
        "libdatadog HTTP exporter initialization failed: ",
        ConsumeError(result.err),
        " (endpoint: ",
        config.endpoint,
        ", mode: ",
        (config.agentless ? "agentless" : "agent"),
        ")"
    );
    return nullptr;
  }

  return std::make_unique<LibDatadogStandaloneHttpExporter>(
      result.ok, config.endpoint, config.agentless
  );
}

}  // namespace dd_win_prof
