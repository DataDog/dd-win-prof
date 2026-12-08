// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include <Windows.h>
#include <gtest/gtest.h>
#include <winsock2.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <set>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "../dd-win-prof/Configuration.h"
#include "../dd-win-prof/ISamplesProvider.h"
#include "../dd-win-prof/ProfileExporter.h"
#include "../dd-win-prof/Profiler.h"
#include "../dd-win-prof/Sample.h"
#include "../dd-win-prof/SampleValueType.h"
#include "../dd-win-prof/SamplesCollector.h"
#include "../dd-win-prof/TagsHelper.h"
#include "../dd-win-prof/ThreadInfo.h"
#include "LocalHttpServer.h"
#include "ProfileTestOutput.h"
#include "pch.h"

class ProfileExporterExportTests : public ::testing::Test {
 protected:
  void SetUp() override {
    previousValuesCount = Sample::ValuesCount;
    // Create configuration and disable export for tests
    config = std::make_unique<Configuration>();
    config->SetExportEnabled(
        false
    );  // Disable export to prevent hanging on network calls

    // Create sample value type definitions
    sampleTypes = {{"cpu-time", "nanoseconds"}, {"cpu-samples", "count"}};

    // Set the global sample values count to match our sample types
    Sample::SetValuesCount(sampleTypes.size());

    // Create exporter
    exporter = std::make_unique<ProfileExporter>(config.get(), sampleTypes);
  }

  void TearDown() override {
    exporter.reset();
    config.reset();
    Sample::SetValuesCount(previousValuesCount);
    if (!debugOutputDirectory.empty()) {
      std::error_code error;
      std::filesystem::remove_all(debugOutputDirectory, error);
      EXPECT_FALSE(error) << error.message();
    }
  }

  std::filesystem::path debugOutputDirectory;
  size_t previousValuesCount;
  std::unique_ptr<Configuration> config;
  std::vector<SampleValueType> sampleTypes;
  std::unique_ptr<ProfileExporter> exporter;

  // Use one known millisecond for independent sessions, without racing the clock.
  void ExportAt(ProfileExporter& exp, int64_t ms, bool final) {
    ASSERT_EQ(
        exp.ExportCurrentProfile(final, ms - 1, ms), FinalExportStatus::NotExported
    );
    if (!final)
      ASSERT_TRUE(exp.FinishExport(
          std::chrono::system_clock::time_point(std::chrono::milliseconds(ms)), false
      ));
  }

  void CheckInvalidLabelKeys() {
    ASSERT_TRUE(exporter->Export());
    auto labels = exporter->_sampleLabels;
    // libdd-c retains strings across ordinary resets, so inject an invalid key
    // instead of relying on an old key going stale.
    constexpr auto invalidKey = (std::numeric_limits<ddc_profile_id>::max)();
    uint64_t frame = 0x1234;
    auto sample = std::make_shared<Sample>(
        100ms, std::make_shared<ThreadInfo>(123, nullptr), &frame, 1
    );
    sample->SetHangId(123);
    exporter->_sampleLabels.hangIdKey = invalidKey;
    EXPECT_FALSE(exporter->Add(sample));
    sample->SetUiHangSampleKind(UiHangSampleKind::Detected);
    EXPECT_FALSE(exporter->Add(sample));
    exporter->_sampleLabels = labels;
    // Fail interning of the other half of the (thread id, hang id) pair too.
    exporter->_sampleLabels.threadKey = invalidKey;
    EXPECT_FALSE(exporter->Add(sample));
    exporter->_sampleLabels = labels;
    exporter->_sampleLabels.uiHangTrueLabel.key = invalidKey;
    EXPECT_FALSE(exporter->Add(sample));
    EXPECT_EQ(exporter->_samplesSinceExport, 0u);
    exporter->_sampleLabels = labels;
    EXPECT_TRUE(exporter->Add(sample));
  }
};

TEST_F(ProfileExporterExportTests, RejectsSamplesWhenRequiredLabelsCannotBeInterned) {
  ASSERT_TRUE(exporter->Initialize());
  CheckInvalidLabelKeys();
}

TEST_F(ProfileExporterExportTests, InitializationWithExportEnabled) {
  // Test that exporter initializes correctly with export enabled
  ASSERT_TRUE(exporter->Initialize());
  EXPECT_TRUE(exporter->IsInitialized());
}

TEST_F(ProfileExporterExportTests, ExportWithoutSamples) {
  // Test export with empty profile
  ASSERT_TRUE(exporter->Initialize());

  // Export should succeed even with no samples
  EXPECT_TRUE(exporter->Export());
}

TEST_F(ProfileExporterExportTests, DebugProfileUsesZstdSuffix) {
  debugOutputDirectory =
      std::filesystem::temp_directory_path() /
      ("dd-win-prof-debug-" + std::to_string(::GetCurrentProcessId()) + "-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  ASSERT_TRUE(std::filesystem::create_directory(debugOutputDirectory));
  exporter->SetDebugPprofPrefix((debugOutputDirectory / "profile_").string());
  exporter->SetDebugPprofFileWritingEnabled(true);
  ASSERT_TRUE(exporter->Initialize());
  ASSERT_TRUE(exporter->Export());

  std::vector<std::filesystem::path> profiles;
  for (const auto& entry : std::filesystem::directory_iterator(debugOutputDirectory)) {
    if (entry.path().extension() == ".pprof") {
      profiles.push_back(entry.path());
    }
  }
  ASSERT_EQ(profiles.size(), 1);
  EXPECT_TRUE(profiles.front().filename().string().ends_with(".zstd.pprof"));
}

TEST_F(ProfileExporterExportTests, ExportWithSamples) {
  // Test export with actual samples
  ASSERT_TRUE(exporter->Initialize());

  // Create a sample with test data using the correct constructor
  std::chrono::nanoseconds timestamp =
      std::chrono::nanoseconds(std::chrono::system_clock::now().time_since_epoch());

  // Create a valid ThreadInfo with a real handle
  HANDLE hThread;
  ::DuplicateHandle(
      ::GetCurrentProcess(),
      ::GetCurrentThread(),
      ::GetCurrentProcess(),
      &hThread,
      0,
      FALSE,
      DUPLICATE_SAME_ACCESS
  );
  auto threadInfo = std::make_shared<ThreadInfo>(::GetCurrentThreadId(), hThread);

  // Create frames array
  uint64_t frames[] = {0x1000, 0x2000, 0x3000};

  // Create sample using constructor
  auto sample = std::make_shared<Sample>(timestamp, threadInfo, frames, 3);

  // Add sample values for both types (cpu-time and cpu-samples)
  sample->AddValue(1000000, 0);  // 1ms CPU time in nanoseconds
  sample->AddValue(1, 1);        // 1 sample count

  // Add sample to exporter
  EXPECT_TRUE(exporter->Add(sample));

  // Export profile
  EXPECT_TRUE(exporter->Export());
}

TEST_F(ProfileExporterExportTests, MultipleExports) {
  // Test multiple consecutive exports
  ASSERT_TRUE(exporter->Initialize());

  // Create a valid ThreadInfo with a real handle
  HANDLE hThread;
  ::DuplicateHandle(
      ::GetCurrentProcess(),
      ::GetCurrentThread(),
      ::GetCurrentProcess(),
      &hThread,
      0,
      FALSE,
      DUPLICATE_SAME_ACCESS
  );
  auto threadInfo = std::make_shared<ThreadInfo>(::GetCurrentThreadId(), hThread);

  for (int i = 0; i < 3; ++i) {
    // Create a sample for each export
    std::chrono::nanoseconds timestamp =
        std::chrono::nanoseconds(std::chrono::system_clock::now().time_since_epoch());

    // Create frames array
    uint64_t frames[] = {
        static_cast<uint64_t>(0x1000 + i * 0x100),
        static_cast<uint64_t>(0x2000 + i * 0x100)
    };

    // Create sample using constructor
    auto sample = std::make_shared<Sample>(timestamp, threadInfo, frames, 2);

    // Add sample values for both types
    sample->AddValue(500000 * (i + 1), 0);  // CPU time in nanoseconds
    sample->AddValue(1, 1);                 // sample count

    EXPECT_TRUE(exporter->Add(sample));
    EXPECT_TRUE(exporter->Export());
  }
}

TEST_F(ProfileExporterExportTests, TagPreparation) {
  // Test that we can prepare tags without errors
  ASSERT_TRUE(exporter->Initialize());

  // This is more of an integration test - if initialization succeeds,
  // tag preparation worked correctly during exporter creation
  EXPECT_TRUE(exporter->IsInitialized());
}

TEST_F(ProfileExporterExportTests, ConfigurationIntegration) {
  // Test that exporter correctly uses Configuration data
  ASSERT_TRUE(exporter->Initialize());

  // Verify that configuration data is being used
  // The exporter should read service name, environment, version, etc. from config
  EXPECT_TRUE(exporter->IsInitialized());

  // Create a sample to ensure we have something to export
  std::chrono::nanoseconds timestamp =
      std::chrono::nanoseconds(std::chrono::system_clock::now().time_since_epoch());

  // Create a valid ThreadInfo with a real handle
  HANDLE hThread;
  ::DuplicateHandle(
      ::GetCurrentProcess(),
      ::GetCurrentThread(),
      ::GetCurrentProcess(),
      &hThread,
      0,
      FALSE,
      DUPLICATE_SAME_ACCESS
  );
  auto threadInfo = std::make_shared<ThreadInfo>(::GetCurrentThreadId(), hThread);

  // Create frames array
  uint64_t frames[] = {0x1000, 0x2000};

  // Create sample using constructor
  auto sample = std::make_shared<Sample>(timestamp, threadInfo, frames, 2);

  // Add sample values for both types
  sample->AddValue(1000000, 0);  // 1ms CPU time in nanoseconds
  sample->AddValue(1, 1);        // 1 sample count

  EXPECT_TRUE(exporter->Add(sample));

  // Export should use the configuration data for tags, URLs, etc.
  EXPECT_TRUE(exporter->Export());
}

// ===========================================================================
// noEnvVars scenarios -- exporter with defaults-only and overridden config
// ===========================================================================

static std::shared_ptr<Sample> CreateTestSample() {
  auto timestamp =
      std::chrono::nanoseconds(std::chrono::system_clock::now().time_since_epoch());
  HANDLE hThread;
  ::DuplicateHandle(
      ::GetCurrentProcess(),
      ::GetCurrentThread(),
      ::GetCurrentProcess(),
      &hThread,
      0,
      FALSE,
      DUPLICATE_SAME_ACCESS
  );
  auto threadInfo = std::make_shared<ThreadInfo>(::GetCurrentThreadId(), hThread);
  uint64_t frames[] = {0x1000, 0x2000};
  auto sample = std::make_shared<Sample>(timestamp, threadInfo, frames, 2);
  sample->AddValue(1000000, 0);
  sample->AddValue(1, 1);
  return sample;
}

TEST_F(ProfileExporterExportTests, ExporterWithDefaultsOnlyConfig) {
  auto defaultsConfig = std::make_unique<Configuration>();
  defaultsConfig->ResetToDefaults();
  defaultsConfig->SetExportEnabled(false);

  std::vector<SampleValueType> types = {
      {"cpu-time", "nanoseconds"}, {"cpu-samples", "count"}
  };
  Sample::SetValuesCount(types.size());

  auto exp = std::make_unique<ProfileExporter>(defaultsConfig.get(), types);
  ASSERT_TRUE(exp->Initialize());
  EXPECT_TRUE(exp->IsInitialized());

  EXPECT_TRUE(exp->Add(CreateTestSample()));
  EXPECT_TRUE(exp->Export());
}

TEST_F(ProfileExporterExportTests, ExporterWithApiOverriddenConfig) {
  auto overriddenConfig = std::make_unique<Configuration>();
  overriddenConfig->ResetToDefaults();
  overriddenConfig->SetServiceName("my-svc");
  overriddenConfig->SetEnvironmentName("staging");
  overriddenConfig->SetVersion("2.0");
  overriddenConfig->SetUserTags(TagsHelper::Parse("team:infra"));
  overriddenConfig->SetUploadInterval(std::chrono::seconds(30));
  overriddenConfig->SetExportEnabled(false);

  std::vector<SampleValueType> types = {
      {"cpu-time", "nanoseconds"}, {"cpu-samples", "count"}
  };
  Sample::SetValuesCount(types.size());

  auto exp = std::make_unique<ProfileExporter>(overriddenConfig.get(), types);
  ASSERT_TRUE(exp->Initialize());
  EXPECT_TRUE(exp->IsInitialized());

  EXPECT_TRUE(exp->Add(CreateTestSample()));
  EXPECT_TRUE(exp->Export());
}

TEST_F(ProfileExporterExportTests, ExporterWithDebugOutputDir) {
  // Use a temp directory for pprof output
  auto tempDir = fs::temp_directory_path() / "dd-win-prof-test-pprof";
  if (fs::exists(tempDir)) {
    fs::remove_all(tempDir);
  }

  auto debugConfig = std::make_unique<Configuration>();
  debugConfig->ResetToDefaults();
  debugConfig->SetProfilesOutputDirectory(tempDir);
  debugConfig->SetExportEnabled(false);

  std::vector<SampleValueType> types = {
      {"cpu-time", "nanoseconds"}, {"cpu-samples", "count"}
  };
  Sample::SetValuesCount(types.size());

  auto exp = std::make_unique<ProfileExporter>(debugConfig.get(), types);
  ASSERT_TRUE(exp->Initialize());
  EXPECT_TRUE(exp->Add(CreateTestSample()));
  EXPECT_TRUE(exp->Export());

  // Verify at least one .pprof file was created
  bool foundPprof = false;
  if (fs::exists(tempDir)) {
    for (auto const& entry : fs::directory_iterator(tempDir)) {
      if (entry.path().extension() == ".pprof") {
        foundPprof = true;
        break;
      }
    }
  }
  EXPECT_TRUE(foundPprof) << "Expected a .pprof file in " << tempDir.string();

  // Cleanup
  if (fs::exists(tempDir)) {
    fs::remove_all(tempDir);
  }
}

#if DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER
TEST_F(ProfileExporterExportTests, StandaloneExportInitializesWithoutConnecting) {
  // Initialization creates the libdatadog exporter without opening a network
  // connection.
  auto agentConfig = std::make_unique<Configuration>();
  agentConfig->ResetToDefaults();
  agentConfig->SetExportEnabled(true);

  std::vector<SampleValueType> types = {
      {"cpu-time", "nanoseconds"}, {"cpu-samples", "count"}
  };
  Sample::SetValuesCount(types.size());

  auto exp = std::make_unique<ProfileExporter>(agentConfig.get(), types);
  EXPECT_TRUE(exp->Initialize());
  EXPECT_TRUE(exp->IsInitialized());

  // Explicit cleanup before destruction to avoid potential deadlocks
  exp->Cleanup();
}
#else
TEST_F(ProfileExporterExportTests, StandaloneHttpExporterDisabledInSdkBuild) {
  auto agentConfig = std::make_unique<Configuration>();
  agentConfig->ResetToDefaults();
  agentConfig->SetExportEnabled(true);

  std::vector<SampleValueType> types = {
      {"cpu-time", "nanoseconds"}, {"cpu-samples", "count"}
  };
  Sample::SetValuesCount(types.size());

  auto exp = std::make_unique<ProfileExporter>(agentConfig.get(), types);
  EXPECT_FALSE(exp->Initialize());
  EXPECT_FALSE(exp->IsInitialized());
}
#endif

TEST(ProfileExporterBuildRumTags, NoApplicationIdNoSessionsNoViewsProducesEmptyList) {
  auto tags = ProfileExporter::BuildRumTags("", {}, {});
  EXPECT_TRUE(tags.empty());
}

TEST(ProfileExporterBuildRumTags, ApplicationIdOnlyProducesSingleEntry) {
  auto tags = ProfileExporter::BuildRumTags("app-uuid", {});
  ASSERT_EQ(tags.size(), 1u);
  EXPECT_EQ(tags[0].first, "rum.application_id");
  EXPECT_EQ(tags[0].second, "app-uuid");
}

TEST(ProfileExporterBuildRumTags, SingleSessionEmitsOneSessionTag) {
  auto tags = ProfileExporter::BuildRumTags("app-uuid", {"s1"});
  ASSERT_EQ(tags.size(), 2u);
  EXPECT_EQ(tags[0].first, "rum.application_id");
  EXPECT_EQ(tags[0].second, "app-uuid");
  EXPECT_EQ(tags[1].first, "rum.session_id");
  EXPECT_EQ(tags[1].second, "s1");
}

TEST(ProfileExporterBuildRumTags, MultipleSessionsEmitOneEntryEach) {
  auto tags = ProfileExporter::BuildRumTags("app-uuid", {"s1", "s2", "s3"});
  ASSERT_EQ(tags.size(), 4u);
  EXPECT_EQ(tags[0].first, "rum.application_id");
  EXPECT_EQ(tags[0].second, "app-uuid");
  // All three session entries reuse the same key and carry distinct values --
  // this is the "repeated tag entries with the same key" multi-value shape.
  EXPECT_EQ(tags[1].first, "rum.session_id");
  EXPECT_EQ(tags[1].second, "s1");
  EXPECT_EQ(tags[2].first, "rum.session_id");
  EXPECT_EQ(tags[2].second, "s2");
  EXPECT_EQ(tags[3].first, "rum.session_id");
  EXPECT_EQ(tags[3].second, "s3");
}

TEST(ProfileExporterBuildRumTags, EmptyApplicationIdSuppressesAppEntryOnly) {
  auto tags = ProfileExporter::BuildRumTags("", {"s1", "s2"});
  ASSERT_EQ(tags.size(), 2u);
  EXPECT_EQ(tags[0].first, "rum.session_id");
  EXPECT_EQ(tags[0].second, "s1");
  EXPECT_EQ(tags[1].first, "rum.session_id");
  EXPECT_EQ(tags[1].second, "s2");
}

TEST(ProfileExporterBuildRumTags, EmptyIdsAreSkipped) {
  auto tags =
      ProfileExporter::BuildRumTags("app-uuid", {"s1", "", "s2"}, {"", "v1", "", "v2"});
  ASSERT_EQ(tags.size(), 5u);
  EXPECT_EQ(tags[0].first, "rum.application_id");
  EXPECT_EQ(tags[1], std::make_pair(std::string("rum.session_id"), std::string("s1")));
  EXPECT_EQ(tags[2], std::make_pair(std::string("rum.session_id"), std::string("s2")));
  EXPECT_EQ(tags[3], std::make_pair(std::string("rum.view_id"), std::string("v1")));
  EXPECT_EQ(tags[4], std::make_pair(std::string("rum.view_id"), std::string("v2")));
}

TEST(ProfileExporterBuildRumTags, ViewsWithoutApplicationOrSessionsEmitOneEntryEach) {
  auto tags = ProfileExporter::BuildRumTags("", {}, {"v1", "v2"});
  ASSERT_EQ(tags.size(), 2u);
  EXPECT_EQ(tags[0], std::make_pair(std::string("rum.view_id"), std::string("v1")));
  EXPECT_EQ(tags[1], std::make_pair(std::string("rum.view_id"), std::string("v2")));
}

TEST(ProfileExporterBuildRumTags, AllSessionAndViewIdsAreEmittedWithoutACap) {
  std::vector<std::string> sessionIds;
  std::vector<std::string> viewIds;
  for (size_t i = 0; i < 32; ++i) {
    sessionIds.push_back("s" + std::to_string(i));
    viewIds.push_back("v" + std::to_string(i));
  }

  auto tags = ProfileExporter::BuildRumTags("app-uuid", sessionIds, viewIds);
  ASSERT_EQ(tags.size(), 1u + sessionIds.size() + viewIds.size());
  EXPECT_EQ(tags[0].first, "rum.application_id");
  EXPECT_EQ(tags[0].second, "app-uuid");
  for (size_t i = 0; i < sessionIds.size(); ++i) {
    EXPECT_EQ(tags[1 + i].first, "rum.session_id");
    EXPECT_EQ(tags[1 + i].second, sessionIds[i]);
  }
  for (size_t i = 0; i < viewIds.size(); ++i) {
    EXPECT_EQ(tags[1 + sessionIds.size() + i].first, "rum.view_id");
    EXPECT_EQ(tags[1 + sessionIds.size() + i].second, viewIds[i]);
  }
}

#if DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER
TEST(ProfileExporterEndpointTests, AgentlessCopiesEndpointInputs) {
  std::unique_ptr<dd_win_prof::StandaloneHttpExporter> created;
  {
    dd_win_prof::StandaloneHttpExporterConfig config{};
    config.endpoint = "example.invalid";
    config.apiKey = "local-test-key";
    config.libraryName = "endpoint-test";
    config.libraryVersion = "1";
    config.family = "windows";
    config.timeoutMs = 10000;
    config.agentless = true;
    config.stableTags = {{"language", "native"}};
    created = dd_win_prof::CreateStandaloneHttpExporter(config);
  }
  ASSERT_NE(created, nullptr);
  created->Cleanup(false);
}

namespace {
Configuration HttpConfiguration(const LocalHttpServer& server) {
  ScopedEnvironment agent("DD_TRACE_AGENT_URL", server.Url());
  ScopedEnvironment pipe("DD_TRACE_PIPE_NAME", "");
  Configuration config;
  config.SetApiKey("");
  config.SetExportEnabled(true);
  config.SetProfilesOutputDirectory({});
  config.SetServiceName("exporter-test");
  return config;
}

std::string Tag(const std::string& body, const std::string& name) {
  auto start = body.find(name + ":");
  if (start == std::string::npos) return {};
  start += name.size() + 1;
  return body.substr(start, body.find_first_of(",\"", start) - start);
}

class ExportRumRecords : public IRumRecordProvider {
 public:
  std::string GetApplicationId() const override { return "test-application"; }
  void ConsumeViewRecords(std::vector<RumViewRecord>& records) override {
    records = {{1700000000000, 1000, "test-view", "Test view", {1000000, 3000000}}};
  }
  void ConsumeSessionRecords(std::vector<RumSessionRecord>& records) override {
    records = {{1700000000000, 1000, "test-session"}};
  }
  std::string GetCurrentSessionId() const override { return "test-session"; }
};
}  // namespace

TEST_F(
    ProfileExporterExportTests, HttpFinalThreadPreservesSequenceIdentityAndRumMetadata
) {
  LocalHttpServer server;
  auto httpConfig = HttpConfiguration(server);
  ExportRumRecords records;
  ProfileExporter exp(&httpConfig, sampleTypes, &records);
  ASSERT_TRUE(exp.Initialize());
  std::thread periodic([&] {
    ASSERT_TRUE(exp.Add(CreateTestSample()));
    EXPECT_TRUE(exp.Export());
  });
  periodic.join();
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::Delivered);
  exp.Cleanup();

  EXPECT_TRUE(server.Error().empty()) << server.Error();
  const auto requests = server.Requests();
  ASSERT_EQ(requests.size(), 2u);
  for (size_t i = 0; i < requests.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(requests[i].headers.find("POST /profiling/v1/input HTTP/1.1\r\n"), 0u);
    const auto& body = requests[i].body;
    for (const auto* field :
         {"\"family\":\"windows\"",
          "\"version\":\"4\"",
          "language:native",
          "runtime_os:windows",
          "service:exporter-test",
          "test-application",
          "\"internal\":{",
          "\"viewId\":\"test-view\"",
          "\"viewName\":\"Test view\"",
          "\"cpuTimeNs\":1000000",
          "\"waitTimeNs\":3000000",
          "\"sessionId\":\"test-session\"",
          "\"timeStamp\":1700000000000",
          "\"duration\":1000"}) {
      EXPECT_NE(body.find(field), std::string::npos) << field;
    }
    EXPECT_EQ(Tag(body, "rum.application_id"), "test-application");
    EXPECT_EQ(Tag(body, "rum.session_id"), "test-session");
    EXPECT_EQ(Tag(body, "rum.view_id"), "test-view");
    EXPECT_EQ(Tag(body, "profile_seq"), std::to_string(i));
    EXPECT_FALSE(Tag(body, "runtime-id").empty());
    EXPECT_EQ(Tag(body, "runtime-id"), Tag(requests[0].body, "runtime-id"));
    EXPECT_EQ(Tag(body, "pid"), std::to_string(GetCurrentProcessId()));
    EXPECT_NE(body.find("filename=\"profile.pprof\""), std::string::npos);
    EXPECT_NE(body.find(std::string("\x28\xb5\x2f\xfd", 4)), std::string::npos);
  }
}

TEST_F(ProfileExporterExportTests, HttpEmitsAllRumTagsWithoutACapOrStaleIds) {
  class BufferedRumRecords : public IRumRecordProvider {
   public:
    std::vector<RumViewRecord> views;
    std::vector<RumSessionRecord> sessions;

    std::string GetApplicationId() const override { return "test-application"; }
    void ConsumeViewRecords(std::vector<RumViewRecord>& records) override {
      views.swap(records);
    }
    void ConsumeSessionRecords(std::vector<RumSessionRecord>& records) override {
      sessions.swap(records);
    }
    std::string GetCurrentSessionId() const override { return {}; }
  } records;

  records.sessions.push_back({});
  records.views.push_back({});
  for (size_t i = 0; i < 32; ++i) {
    records.sessions.push_back({0, 1, "session-" + std::to_string(i)});
    records.views.push_back({0, 1, "view-" + std::to_string(i), "", {}});
  }

  LocalHttpServer server;
  auto httpConfig = HttpConfiguration(server);
  ProfileExporter exp(&httpConfig, sampleTypes, &records);
  ASSERT_TRUE(exp.Initialize());
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  EXPECT_TRUE(exp.Export());
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::Delivered);
  exp.Cleanup();

  EXPECT_TRUE(server.Error().empty()) << server.Error();
  const auto requests = server.Requests();
  ASSERT_EQ(requests.size(), 2u);
  const auto& body = requests[0].body;
  constexpr std::string_view tagField = "\"tags_profiler\":\"";
  const auto fieldStart = body.find(tagField);
  ASSERT_NE(fieldStart, std::string::npos);
  const auto valuesStart = fieldStart + tagField.size();
  const auto valuesEnd = body.find('"', valuesStart);
  ASSERT_NE(valuesEnd, std::string::npos);
  const auto tags = "," + body.substr(valuesStart, valuesEnd - valuesStart) + ",";
  for (size_t i = 0; i < 32; ++i) {
    SCOPED_TRACE(i);
    EXPECT_NE(
        tags.find(",rum.session_id:session-" + std::to_string(i) + ","),
        std::string::npos
    );
    EXPECT_NE(
        tags.find(",rum.view_id:view-" + std::to_string(i) + ","), std::string::npos
    );
  }
  EXPECT_EQ(body.find("rum.session_id:,"), std::string::npos);
  EXPECT_EQ(body.find("rum.view_id:,"), std::string::npos);
  EXPECT_EQ(Tag(requests[1].body, "rum.application_id"), "test-application");
  EXPECT_TRUE(Tag(requests[1].body, "rum.session_id").empty());
  EXPECT_TRUE(Tag(requests[1].body, "rum.view_id").empty());
}

TEST_F(ProfileExporterExportTests, HttpReadsApplicationIdSetWhileRecordsAreConsumed) {
  // The first SetRumSession and its records land between the exporter's reads.
  class LateApplicationId : public IRumRecordProvider {
   public:
    std::string applicationId;

    std::string GetApplicationId() const override { return applicationId; }
    void ConsumeViewRecords(std::vector<RumViewRecord>& records) override {
      applicationId = "late-application";
      records = {{0, 1, "late-view", "", {}}};
    }
    void ConsumeSessionRecords(std::vector<RumSessionRecord>& records) override {
      records = {{0, 1, "late-session"}};
    }
    std::string GetCurrentSessionId() const override { return {}; }
  } records;

  LocalHttpServer server;
  auto httpConfig = HttpConfiguration(server);
  ProfileExporter exp(&httpConfig, sampleTypes, &records);
  ASSERT_TRUE(exp.Initialize());
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::Delivered);
  exp.Cleanup();

  EXPECT_TRUE(server.Error().empty()) << server.Error();
  const auto requests = server.Requests();
  ASSERT_EQ(requests.size(), 1u);
  EXPECT_EQ(Tag(requests[0].body, "rum.application_id"), "late-application");
  EXPECT_EQ(Tag(requests[0].body, "rum.session_id"), "late-session");
  EXPECT_EQ(Tag(requests[0].body, "rum.view_id"), "late-view");
}

TEST_F(ProfileExporterExportTests, HttpResponsePolicyAcrossFinalThreadTransition) {
  for (const auto status : {200, 202, 204, 403, 404, 500, 504}) {
    SCOPED_TRACE(status);
    LocalHttpServer server({status});
    auto httpConfig = HttpConfiguration(server);
    ProfileExporter exp(&httpConfig, sampleTypes);
    ASSERT_TRUE(exp.Initialize());
    // Periodic and final exports only report delivery for a 2xx response.
    std::thread periodic([&] {
      EXPECT_TRUE(exp.Add(CreateTestSample()));
      EXPECT_EQ(exp.Export(), status < 300);
    });
    periodic.join();
    ASSERT_TRUE(exp.Add(CreateTestSample()));
    EXPECT_EQ(
        exp.ExportFinal(),
        status < 300 ? FinalExportStatus::Delivered : FinalExportStatus::NetworkFailed
    );
    exp.Cleanup();
    EXPECT_TRUE(server.Error().empty()) << server.Error();
    const auto requests = server.Requests();
    ASSERT_EQ(requests.size(), 2u);
    EXPECT_EQ(Tag(requests.back().body, "profile_seq"), "1");
  }
}

TEST_F(ProfileExporterExportTests, HttpPeriodicFailuresRecoverAcrossThreadChange) {
  // A failed periodic export still resets the profile, so the next one sends the
  // next sequence number.
  LocalHttpServer server({0, 500, 0, 202, 0});
  auto httpConfig = HttpConfiguration(server);
  ProfileExporter exp(&httpConfig, sampleTypes);
  ASSERT_TRUE(exp.Initialize());
  auto send = [&](bool expected) {
    ASSERT_TRUE(exp.Add(CreateTestSample()));
    EXPECT_EQ(exp.Export(), expected);
  };
  std::thread periodic([&] {
    send(false);
    send(false);
  });
  periodic.join();
  send(false);
  send(true);
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::NetworkFailed);
  exp.Cleanup();
  EXPECT_TRUE(server.Error().empty()) << server.Error();
  const auto requests = server.Requests();
  ASSERT_EQ(requests.size(), 5u);
  for (size_t i = 0; i < requests.size(); ++i) {
    EXPECT_EQ(Tag(requests[i].body, "profile_seq"), std::to_string(i));
  }
}

TEST_F(ProfileExporterExportTests, HttpTimeoutIsBoundedAndRecoverableTransportError) {
  LocalHttpServer server({-1, 202});
  auto httpConfig = HttpConfiguration(server);
  ProfileExporter exp(&httpConfig, sampleTypes);
  ASSERT_TRUE(exp.Initialize());
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  const auto start = std::chrono::steady_clock::now();
  EXPECT_FALSE(exp.Export());
  const auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_GE(elapsed, std::chrono::seconds(8));
  EXPECT_LT(elapsed, std::chrono::seconds(15));
  EXPECT_TRUE(server.Error().empty()) << server.Error();
  EXPECT_TRUE(exp.Add(CreateTestSample()));
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::Delivered);
  exp.Cleanup();
  EXPECT_EQ(server.Requests().size(), 2u);
}

TEST_F(ProfileExporterExportTests, HttpFailureStillResetsAndAllowsNextExport) {
  WSADATA data{};
  ASSERT_EQ(WSAStartup(MAKEWORD(2, 2), &data), 0);
  struct WinsockCleanup {
    ~WinsockCleanup() { WSACleanup(); }
  } winsock;
  SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  ASSERT_NE(socket, INVALID_SOCKET);
  struct SocketCleanup {
    SOCKET s;
    ~SocketCleanup() { closesocket(s); }
  } close{socket};
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(bind(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
  int size = sizeof(address);
  ASSERT_EQ(getsockname(socket, reinterpret_cast<sockaddr*>(&address), &size), 0);
  const char* variable = "DD_TRACE_AGENT_URL";
  DWORD length = GetEnvironmentVariableA(variable, nullptr, 0);
  std::string previous(length, '\0');
  if (length) ASSERT_NE(GetEnvironmentVariableA(variable, previous.data(), length), 0u);
  struct RestoreEnvironment {
    const char* name;
    const std::string& value;
    ~RestoreEnvironment() {
      SetEnvironmentVariableA(name, value.empty() ? nullptr : value.c_str());
    }
  } restore{variable, previous};
  auto endpoint = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
  ASSERT_TRUE(SetEnvironmentVariableA(variable, endpoint.c_str()));
  Configuration httpConfig;
  httpConfig.SetApiKey("");
  httpConfig.SetExportEnabled(true);
  int resetCalls = 0;
  // The encoding API has C function pointers, so track resets on this test thread.
  static thread_local int* resets;
  resets = &resetCalls;
  dd_win_prof::ProfileEncodingApi api;
  api.reset = [](ddc_profile* p) {
    ++*resets;
    return ddc_profile_reset(p);
  };
  ProfileExporter http(&httpConfig, sampleTypes, nullptr, nullptr, nullptr, api);
  ASSERT_TRUE(http.Initialize());
  for (int i = 0; i < 2; ++i) {
    ASSERT_TRUE(http.Add(CreateTestSample()));
    EXPECT_FALSE(http.Export());
    EXPECT_EQ(resetCalls, i + 1);
  }
  ASSERT_TRUE(http.Add(CreateTestSample()));
  EXPECT_EQ(http.ExportFinal(), FinalExportStatus::NetworkFailed);
  http.Cleanup();
  resets = nullptr;
}

TEST_F(ProfileExporterExportTests, HttpCustomDefinitionsSurviveReset) {
  debugOutputDirectory =
      std::filesystem::temp_directory_path() /
      ("dd-win-prof-http-raw-" + std::to_string(::GetCurrentProcessId()) + "-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  ASSERT_TRUE(std::filesystem::create_directory(debugOutputDirectory));

  LocalHttpServer server;
  auto httpConfig = HttpConfiguration(server);
  const std::vector<SampleValueType> definitions{
      {std::string("wait\0time", 9), std::string("nano\0seconds", 12)},
      {"cpu-time", "count"}
  };
  ProfileExporter exp(&httpConfig, definitions);
  exp.SetDebugPprofPrefix((debugOutputDirectory / "profile_").string());
  exp.SetDebugPprofFileWritingEnabled(true);
  ASSERT_TRUE(exp.Initialize());
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  ASSERT_TRUE(exp.Export());
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  ASSERT_EQ(exp.ExportFinal(), FinalExportStatus::Delivered);
  exp.Cleanup();
  ASSERT_TRUE(server.Error().empty()) << server.Error();
  const auto requests = server.Requests();
  ASSERT_EQ(requests.size(), 2u);
  std::vector<std::filesystem::path> diskProfiles;
  for (const auto& entry : std::filesystem::directory_iterator(debugOutputDirectory)) {
    if (entry.path().filename().string().ends_with(".zstd.pprof"))
      diskProfiles.push_back(entry.path());
  }
  // Debug filenames sort by export time, then by the same-millisecond collision index.
  std::sort(diskProfiles.begin(), diskProfiles.end());
  ASSERT_EQ(diskProfiles.size(), requests.size());
  for (size_t i = 0; i < requests.size(); ++i) {
    EXPECT_EQ(Tag(requests[i].body, "profile_seq"), std::to_string(i));
    EXPECT_NE(requests[i].body.find("service:exporter-test"), std::string::npos);

    // Verify libdatadog sends the exact libdd-c Zstd bytes without re-encoding.
    std::ifstream in(diskProfiles[i], std::ios::binary);
    ASSERT_TRUE(in) << diskProfiles[i];
    const std::string diskBytes(
        (std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()
    );
    const std::string httpBytes = ExtractHttpTestProfile(requests[i].body);
    EXPECT_EQ(httpBytes, diskBytes);

    WriteHttpTestProfile(
        "http-custom-" + std::to_string(i + 1) + ".pprof", requests[i].body
    );
  }
}
#endif  // DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER

TEST_F(ProfileExporterExportTests, OptionalInvalidUtf8LabelPreservesSample) {
  std::vector<uint8_t> delivered;
  auto callback = [](const ProfilingData* data, void* userData) {
    if (data && data->result == 0 && data->pprof_bytes && data->pprof_size > 0) {
      auto& out = *static_cast<std::vector<uint8_t>*>(userData);
      out.assign(data->pprof_bytes, data->pprof_bytes + data->pprof_size);
    }
  };
  ProfileExporter exp(config.get(), sampleTypes, nullptr, callback, &delivered);
  ASSERT_TRUE(exp.Initialize());
  auto sample = CreateTestSample();
  // Valid view_id with invalid UTF-8 view_name: optional label must be omitted
  // rather than discarding the entire sample.
  sample->SetRumViewContext({"valid-view-id", std::string("\xff\xfe", 2)});
  EXPECT_TRUE(exp.Add(sample));
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::Delivered);
  exp.Cleanup();
  ASSERT_GT(delivered.size(), 4u);
  EXPECT_EQ(
      std::vector<uint8_t>(delivered.begin(), delivered.begin() + 4),
      (std::vector<uint8_t>{0x28, 0xb5, 0x2f, 0xfd})
  );
}

// ===========================================================================
// Failure-safe initialization and exactly-once final delivery
// ===========================================================================

namespace {
int serializeFailures = 0;
int serializeCalls = 0;

ddc_profile_status SerializeWithFailure(
    ddc_profile* profile,
    int64_t startNs,
    int64_t endNs,
    ddc_profile_sink sink,
    void* context
) {
  ++serializeCalls;
  if (serializeFailures > 0) {
    --serializeFailures;
    return DDC_PROFILE_COMPRESSION;
  }
  return ddc_profile_serialize(profile, startNs, endNs, sink, context);
}

dd_win_prof::ProfileEncodingApi FailingSerializeApi(int failures) {
  serializeFailures = failures;
  serializeCalls = 0;
  dd_win_prof::ProfileEncodingApi api;
  api.serialize = SerializeWithFailure;
  return api;
}

ddc_profile_status SerializeThrows(
    ddc_profile*, int64_t, int64_t, ddc_profile_sink, void*
) {
  ++serializeCalls;
  throw std::runtime_error("serialize failure");
}

struct FinalCallbackState {
  int calls = 0;
  std::vector<uint32_t> results;
  std::vector<bool> isLast;
  bool throwOnLast = false;
};

void DD_WIN_PROF_CALL RecordFinalCallback(const ProfilingData* data, void* userData) {
  auto& state = *static_cast<FinalCallbackState*>(userData);
  ++state.calls;
  state.results.push_back(data->result);
  state.isLast.push_back(data->is_last != 0);
  if (state.throwOnLast && data->is_last != 0) {
    throw std::runtime_error("callback failure");
  }
}

class BufferedRumRecords : public IRumRecordProvider {
 public:
  std::string applicationId;
  std::vector<RumViewRecord> views;
  std::vector<RumSessionRecord> sessions;

  std::string GetApplicationId() const override { return applicationId; }
  void ConsumeViewRecords(std::vector<RumViewRecord>& records) override {
    views.swap(records);
  }
  void ConsumeSessionRecords(std::vector<RumSessionRecord>& records) override {
    sessions.swap(records);
  }
  std::string GetCurrentSessionId() const override { return {}; }
};

#if DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER
Configuration HttpConfigurationWithUrl(const std::string& url) {
  ScopedEnvironment agent("DD_TRACE_AGENT_URL", url);
  ScopedEnvironment pipe("DD_TRACE_PIPE_NAME", "");
  Configuration config;
  config.SetApiKey("");
  config.SetExportEnabled(true);
  config.SetProfilesOutputDirectory({});
  return config;
}
#endif

void ExpectRejectsUse(ProfileExporter& exporter) {
  EXPECT_FALSE(exporter.Add(CreateTestSample()));
  EXPECT_FALSE(exporter.Export());
}
}  // namespace

TEST_F(ProfileExporterExportTests, FailedInitializationIsNotUsableAndIsSafeToDestroy) {
  // Invalid UTF-8 in a sample type definition makes the aggregator fail after
  // symbolication was created. Keep two sample types so CreateTestSample()
  // can populate both slots without throwing on index bounds.
  std::vector<SampleValueType> invalidTypes = {
      {std::string(1, '\xff'), "nanoseconds"}, {"cpu-samples", "count"}
  };
  Sample::SetValuesCount(invalidTypes.size());
  FinalCallbackState state;
  auto exp = std::make_unique<ProfileExporter>(
      config.get(), invalidTypes, nullptr, RecordFinalCallback, &state
  );
  for (int attempt = 0; attempt < 2; ++attempt) {
    SCOPED_TRACE(attempt);
    EXPECT_FALSE(exp->Initialize());
    EXPECT_FALSE(exp->IsInitialized());
    ExpectRejectsUse(*exp);
    EXPECT_EQ(exp->ExportFinal(), FinalExportStatus::NotInitialized);
  }
  exp->Cleanup();
  exp.reset();
  EXPECT_EQ(state.calls, 0);
}

#if DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER
TEST_F(ProfileExporterExportTests, FailedExporterCreationCanBeRetried) {
  LocalHttpServer server;
  // An unparsable agent URL makes exporter creation fail.
  auto httpConfig = HttpConfigurationWithUrl("http://invalid host:1");
  ProfileExporter exp(&httpConfig, sampleTypes);
  ASSERT_FALSE(exp.Initialize());
  EXPECT_FALSE(exp.IsInitialized());
  ExpectRejectsUse(exp);
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::NotInitialized);

  httpConfig = HttpConfiguration(server);
  ASSERT_TRUE(exp.Initialize());
  EXPECT_TRUE(exp.IsInitialized());
  EXPECT_FALSE(exp.Initialize());
  EXPECT_TRUE(exp.IsInitialized());
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  EXPECT_TRUE(exp.Export());
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::Delivered);
  exp.Cleanup();
  EXPECT_TRUE(server.Error().empty()) << server.Error();
  const auto requests = server.Requests();
  ASSERT_EQ(requests.size(), 2u);
  EXPECT_EQ(Tag(requests[0].body, "profile_seq"), "0");
  EXPECT_EQ(Tag(requests[1].body, "profile_seq"), "1");
}
#endif

TEST_F(
    ProfileExporterExportTests,
    SameMillisecondDebugExportsKeepDistinctProfilesAndCompanions
) {
  debugOutputDirectory = fs::temp_directory_path() /
                         std::format(
                             "dd-win-prof-collision-{}-{}",
                             ::GetCurrentProcessId(),
                             std::chrono::steady_clock::now().time_since_epoch().count()
                         );
  ASSERT_TRUE(fs::create_directory(debugOutputDirectory));
  config->SetProfilesOutputDirectory(debugOutputDirectory);
  const auto base = (debugOutputDirectory / "profile_20231114T221320Z").string();
  std::ofstream(base + ".zstd.pprof") << "historical";
  std::ofstream(base + "_123_0000000000.rum-views.json") << "orphan";
  BufferedRumRecords records;
  for (int session = 0; session < 2; ++session) {
    ProfileExporter exp(config.get(), sampleTypes, &records);
    ASSERT_TRUE(exp.Initialize());
    for (int flush = 0; flush < 2; ++flush) {
      auto index = session * 2 + flush + 1;
      auto sample = CreateTestSample();
      sample->SetHangId(index);
      ASSERT_TRUE(exp.Add(sample));
      records.views = {{0, 1, std::format("view-{}", index), "view", {}}};
      ExportAt(exp, 1700000000123, flush == 1);
    }
  }
  auto read = [](const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
  };
  EXPECT_EQ(read(base + ".zstd.pprof"), "historical");
  EXPECT_EQ(read(base + "_123_0000000000.rum-views.json"), "orphan");
  for (int index = 1; index <= 4; ++index) {
    const auto exportPathPrefix = std::format("{}_123_{:010}", base, index);
    auto bytes = read(exportPathPrefix + ".zstd.pprof");
    ASSERT_FALSE(bytes.empty());
    EXPECT_NE(
        read(exportPathPrefix + ".rum-views.json").find(std::format("view-{}", index)),
        std::string::npos
    );
    WriteTestProfile(
        std::format("disk-{}.pprof", index),
        {reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()}
    );
  }
}

TEST_F(ProfileExporterExportTests, FinalCallbackFailureIsReportedOnceAndSealsExporter) {
  FinalCallbackState state;
  state.throwOnLast = true;
  {
    ProfileExporter exp(
        config.get(), sampleTypes, nullptr, RecordFinalCallback, &state
    );
    ASSERT_TRUE(exp.Initialize());
    ASSERT_TRUE(exp.Add(CreateTestSample()));
    EXPECT_TRUE(exp.Export());
    ASSERT_TRUE(exp.Add(CreateTestSample()));
    EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::CallbackFailed);
    EXPECT_TRUE(exp.IsFinalized());
    EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::AlreadyFinalized);
    ExpectRejectsUse(exp);
    exp.Cleanup();
    EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::NotInitialized);
  }
  ASSERT_EQ(state.calls, 2);
  EXPECT_EQ(state.isLast, (std::vector<bool>{false, true}));
  EXPECT_EQ(state.results, (std::vector<uint32_t>{0, 0}));
}

TEST_F(ProfileExporterExportTests, FinalBuildFailureReportsOneLastErrorToCallback) {
  FinalCallbackState state;
  ProfileExporter exp(
      config.get(),
      sampleTypes,
      nullptr,
      RecordFinalCallback,
      &state,
      FailingSerializeApi(1)
  );
  ASSERT_TRUE(exp.Initialize());
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::ProfileBuildFailed);
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::AlreadyFinalized);
  exp.Cleanup();
  EXPECT_EQ(serializeCalls, 1);
  ASSERT_EQ(state.calls, 1);
  EXPECT_EQ(
      state.results.front(),
      static_cast<uint32_t>(ProfilingErrorCode::SerializationFailed)
  );
  EXPECT_TRUE(state.isLast.front());
}

TEST_F(ProfileExporterExportTests, FinalInternalErrorNotifiesCallbackOnce) {
  FinalCallbackState state;
  serializeCalls = 0;
  dd_win_prof::ProfileEncodingApi api;
  api.serialize = SerializeThrows;
  ProfileExporter exp(
      config.get(), sampleTypes, nullptr, RecordFinalCallback, &state, api
  );
  ASSERT_TRUE(exp.Initialize());
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::InternalError);
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::AlreadyFinalized);
  ExpectRejectsUse(exp);
  exp.Cleanup();
  EXPECT_EQ(serializeCalls, 1);
  ASSERT_EQ(state.calls, 1);
  EXPECT_EQ(
      state.results.front(), static_cast<uint32_t>(ProfilingErrorCode::InternalError)
  );
  EXPECT_TRUE(state.isLast.front());
}

#if DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER
TEST_F(ProfileExporterExportTests, FinalNetworkFailureIsReportedOnceAndNotRetried) {
  // 403 is a rejected response; 0 is a transport error.
  for (const auto status : {403, 0}) {
    SCOPED_TRACE(status);
    LocalHttpServer server({status});
    auto httpConfig = HttpConfiguration(server);
    {
      ProfileExporter exp(&httpConfig, sampleTypes);
      ASSERT_TRUE(exp.Initialize());
      ASSERT_TRUE(exp.Add(CreateTestSample()));
      EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::NetworkFailed);
      EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::AlreadyFinalized);
      ExpectRejectsUse(exp);
      exp.Cleanup();
    }
    EXPECT_TRUE(server.Error().empty()) << server.Error();
    EXPECT_EQ(server.Requests().size(), 1u);
  }
}
#endif

TEST_F(ProfileExporterExportTests, FinalLocalWriteFailureIsReported) {
  const auto missing =
      fs::temp_directory_path() /
      ("dd-win-prof-missing-" + std::to_string(::GetCurrentProcessId()) + "-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  ASSERT_FALSE(fs::exists(missing));
  exporter->SetDebugPprofPrefix((missing / "profile_").string());
  exporter->SetDebugPprofFileWritingEnabled(true);
  ASSERT_TRUE(exporter->Initialize());
  ASSERT_TRUE(exporter->Add(CreateTestSample()));
  // Debug file failures never fail an export.
  EXPECT_TRUE(exporter->Export());
  ASSERT_TRUE(exporter->Add(CreateTestSample()));
  const auto status = exporter->ExportFinal();
  EXPECT_EQ(status, FinalExportStatus::LocalWriteFailed);
  EXPECT_TRUE(IsExportSuccessful(status));
  EXPECT_EQ(exporter->ExportFinal(), FinalExportStatus::AlreadyFinalized);
  EXPECT_FALSE(fs::exists(missing));
}

TEST_F(ProfileExporterExportTests, FinalExportWithoutSinkIsNotExported) {
  ASSERT_FALSE(exporter->IsDebugPprofFileWritingEnabled());
  ASSERT_TRUE(exporter->Initialize());
  ASSERT_TRUE(exporter->Add(CreateTestSample()));
  EXPECT_TRUE(exporter->Export());
  ASSERT_TRUE(exporter->Add(CreateTestSample()));
  const auto status = exporter->ExportFinal();
  EXPECT_EQ(status, FinalExportStatus::NotExported);
  EXPECT_TRUE(IsExportSuccessful(status));
  EXPECT_EQ(exporter->ExportFinal(), FinalExportStatus::AlreadyFinalized);
}

#if DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER
TEST_F(ProfileExporterExportTests, FinalNetworkAndLocalFailureReportsNetwork) {
  const auto missing =
      fs::temp_directory_path() /
      ("dd-win-prof-missing-" + std::to_string(::GetCurrentProcessId()) + "-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  ASSERT_FALSE(fs::exists(missing));
  LocalHttpServer server({403});
  auto httpConfig = HttpConfiguration(server);
  ProfileExporter exp(&httpConfig, sampleTypes);
  exp.SetDebugPprofPrefix((missing / "profile_").string());
  exp.SetDebugPprofFileWritingEnabled(true);
  ASSERT_TRUE(exp.Initialize());
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::NetworkFailed);
  exp.Cleanup();
  EXPECT_TRUE(server.Error().empty()) << server.Error();
  EXPECT_EQ(server.Requests().size(), 1u);
  EXPECT_FALSE(fs::exists(missing));
}

TEST_F(ProfileExporterExportTests, PreSendFailureIsReportedAsBuildFailure) {
  LocalHttpServer server;
  auto httpConfig = HttpConfiguration(server);
  // libdatadog rejects a tag that ends with a colon, so the per-export tags cannot be
  // prepared and nothing is sent.
  BufferedRumRecords records;
  records.applicationId = "app:";
  ProfileExporter exp(&httpConfig, sampleTypes, &records);
  ASSERT_TRUE(exp.Initialize());
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  EXPECT_FALSE(exp.Export());
  ASSERT_TRUE(exp.Add(CreateTestSample()));
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::ProfileBuildFailed);
  exp.Cleanup();
  EXPECT_TRUE(server.Error().empty()) << server.Error();
  EXPECT_TRUE(server.Requests().empty());
}
#endif

TEST_F(ProfileExporterExportTests, InitializeRejectedAfterCleanup) {
  ASSERT_TRUE(exporter->Initialize());
  exporter->Cleanup();
  EXPECT_FALSE(exporter->IsInitialized());
  EXPECT_FALSE(exporter->Initialize());
  EXPECT_FALSE(exporter->IsInitialized());
  EXPECT_EQ(exporter->ExportFinal(), FinalExportStatus::NotInitialized);
}

TEST_F(ProfileExporterExportTests, CleanupAndDestructionNeverSendTheFinalProfile) {
  FinalCallbackState state;
  {
    ProfileExporter callback(
        config.get(), sampleTypes, nullptr, RecordFinalCallback, &state
    );
    ASSERT_TRUE(callback.Initialize());
    ASSERT_TRUE(callback.Add(CreateTestSample()));
    callback.Cleanup();
    EXPECT_EQ(callback.ExportFinal(), FinalExportStatus::NotInitialized);
  }
#if DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER
  LocalHttpServer server;
  auto httpConfig = HttpConfiguration(server);
  {
    // Destroyed without Cleanup or a final export.
    ProfileExporter http(&httpConfig, sampleTypes);
    ASSERT_TRUE(http.Initialize());
    ASSERT_TRUE(http.Add(CreateTestSample()));
  }
  EXPECT_TRUE(server.Requests().empty());
#endif
  static_assert(std::is_nothrow_destructible_v<ProfileExporter>);
  EXPECT_EQ(state.calls, 0);
}

#if DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER
TEST_F(ProfileExporterExportTests, FailedFinalDeliveryDoesNotLeakIntoNextSession) {
  BufferedRumRecords records;
  // A failed build must still consume the session's RUM records; a failed send
  // consumes them with the request.
  for (const bool buildFails : {true, false}) {
    SCOPED_TRACE(buildFails);
    {
      LocalHttpServer server({403});
      auto httpConfig = HttpConfiguration(server);
      records.views = {{0, 1, "stale-view", "Stale", {}}};
      records.sessions = {{0, 1, "stale-session"}};
      ProfileExporter session(
          &httpConfig,
          sampleTypes,
          &records,
          nullptr,
          nullptr,
          FailingSerializeApi(buildFails ? 1 : 0)
      );
      ASSERT_TRUE(session.Initialize());
      ASSERT_TRUE(session.Add(CreateTestSample()));
      EXPECT_EQ(
          session.ExportFinal(),
          buildFails ? FinalExportStatus::ProfileBuildFailed
                     : FinalExportStatus::NetworkFailed
      );
      session.Cleanup();
      EXPECT_EQ(server.Requests().size(), buildFails ? 0u : 1u);
    }
    EXPECT_TRUE(records.views.empty());
    EXPECT_TRUE(records.sessions.empty());

    LocalHttpServer server;
    auto httpConfig = HttpConfiguration(server);
    records.views = {{0, 1, "fresh-view", "Fresh", {}}};
    ProfileExporter next(&httpConfig, sampleTypes, &records);
    ASSERT_TRUE(next.Initialize());
    ASSERT_TRUE(next.Add(CreateTestSample()));
    EXPECT_EQ(next.ExportFinal(), FinalExportStatus::Delivered);
    next.Cleanup();
    const auto requests = server.Requests();
    ASSERT_EQ(requests.size(), 1u);
    EXPECT_EQ(Tag(requests[0].body, "profile_seq"), "0");
    EXPECT_EQ(Tag(requests[0].body, "rum.view_id"), "fresh-view");
    EXPECT_EQ(requests[0].body.find("stale-"), std::string::npos);
  }
}
#endif

namespace {
class OneSampleProvider : public ISamplesProvider {
 public:
  size_t MoveSamples(std::vector<Sample>& destination) override {
    if (_moved) {
      return 0;
    }
    _moved = true;
    destination.push_back(std::move(*CreateTestSample()));
    return 1;
  }
  const char* GetName() override { return "one-sample"; }

 private:
  bool _moved = false;
};
}  // namespace

TEST_F(ProfileExporterExportTests, SamplesCollectorStopReturnsFinalStatus) {
  FinalCallbackState state;
  ProfileExporter exp(config.get(), sampleTypes, nullptr, RecordFinalCallback, &state);
  ASSERT_TRUE(exp.Initialize());
  OneSampleProvider provider;
  SamplesCollector collector(config.get(), &exp);
  collector.Register(&provider);
  collector.Start();
  EXPECT_EQ(collector.Stop(false), FinalExportStatus::Delivered);
  EXPECT_TRUE(exp.IsFinalized());
  exp.Cleanup();
  ASSERT_EQ(state.calls, 1);
  EXPECT_TRUE(state.isLast.front());
}

TEST_F(ProfileExporterExportTests, SamplesCollectorStopSkipsFinalExportOnShutdown) {
  FinalCallbackState state;
  ProfileExporter exp(config.get(), sampleTypes, nullptr, RecordFinalCallback, &state);
  ASSERT_TRUE(exp.Initialize());
  OneSampleProvider provider;
  SamplesCollector collector(config.get(), &exp);
  collector.Register(&provider);
  collector.Start();
  EXPECT_EQ(collector.Stop(true), std::nullopt);
  EXPECT_FALSE(exp.IsFinalized());
  exp.Cleanup(true);
  EXPECT_EQ(state.calls, 0);
}

#if DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER
// ===========================================================================
// Process-scoped RUM state read by successive exporters
// ===========================================================================

namespace {
class RumContextTests : public ProfileExporterExportTests {
 protected:
  void TearDown() override {
    *Profiler::GetConfiguration() = Configuration();
    ProfileExporterExportTests::TearDown();
  }
};

std::vector<std::string> Tags(const std::string& body, const std::string& name) {
  std::vector<std::string> values;
  const auto prefix = name + ":";
  for (auto start = body.find(prefix); start != std::string::npos;
       start = body.find(prefix, start)) {
    start += prefix.size();
    values.push_back(body.substr(start, body.find_first_of(",\"", start) - start));
  }
  return values;
}
}  // namespace

TEST_F(RumContextTests, AppIdSetBeforeStartReachesTheRunExporter) {
  LocalHttpServer server;
  *Profiler::GetConfiguration() = HttpConfiguration(server);
  Profiler profiler;
  RumSessionContext session{"app-1", "session-1"};
  ASSERT_TRUE(profiler.SetRumSession(&session));
  ASSERT_TRUE(profiler.StartProfiling());
  profiler.StopProfiling();

  EXPECT_TRUE(server.Error().empty()) << server.Error();
  const auto requests = server.Requests();
  ASSERT_EQ(requests.size(), 1u);
  EXPECT_EQ(Tag(requests[0].body, "rum.application_id"), "app-1");
}

TEST_F(RumContextTests, AppIdSetDuringRunReachesTheFreshExporterAfterRestart) {
  LocalHttpServer server;
  *Profiler::GetConfiguration() = HttpConfiguration(server);
  Profiler profiler;
  RumSessionContext session{"app-1", "session-1"};
  RumViewValues firstView{"view-1", "First"};
  RumViewValues secondView{"view-2", "Second"};

  ASSERT_TRUE(profiler.StartProfiling());
  ASSERT_TRUE(profiler.SetRumSession(&session));
  ASSERT_TRUE(profiler.SetRumView(&firstView));
  ASSERT_TRUE(profiler.SetRumView(nullptr));
  profiler.StopProfiling();

  // The first run's exporter is destroyed: these updates reach only the RUM state,
  // and the second run's exporter reads it.
  ASSERT_TRUE(profiler.SetRumView(&secondView));
  ASSERT_TRUE(profiler.SetRumView(nullptr));
  ASSERT_TRUE(profiler.StartProfiling());
  profiler.StopProfiling();

  EXPECT_TRUE(server.Error().empty()) << server.Error();
  const auto requests = server.Requests();
  ASSERT_EQ(requests.size(), 2u);
  EXPECT_EQ(Tag(requests[0].body, "rum.application_id"), "app-1");
  EXPECT_EQ(Tags(requests[0].body, "rum.view_id"), std::vector<std::string>{"view-1"});
  EXPECT_EQ(Tag(requests[1].body, "rum.application_id"), "app-1");
  EXPECT_EQ(Tags(requests[1].body, "rum.view_id"), std::vector<std::string>{"view-2"});
}

TEST_F(RumContextTests, ConcurrentRumUpdatesAreExportedExactlyOnce) {
  LocalHttpServer server;
  auto httpConfig = HttpConfiguration(server);
  Profiler profiler;
  ProfileExporter exp(&httpConfig, sampleTypes, &profiler);
  ASSERT_TRUE(exp.Initialize());

  constexpr size_t viewCount = 200;
  std::atomic<bool> done = false;
  std::thread writer([&] {
    RumSessionContext session{"app-1", "session-1"};
    EXPECT_TRUE(profiler.SetRumSession(&session));
    for (size_t i = 0; i < viewCount; ++i) {
      EXPECT_TRUE(profiler.EnterView("page"));
      EXPECT_TRUE(profiler.LeaveCurrentView());
      if (i % 20 == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
    done = true;
  });
  do {
    EXPECT_TRUE(exp.Add(CreateTestSample()));
    EXPECT_TRUE(exp.Export());
  } while (!done);
  writer.join();
  EXPECT_TRUE(exp.Add(CreateTestSample()));
  EXPECT_EQ(exp.ExportFinal(), FinalExportStatus::Delivered);
  exp.Cleanup();

  EXPECT_TRUE(server.Error().empty()) << server.Error();
  const auto requests = server.Requests();
  ASSERT_GE(requests.size(), 2u);
  std::vector<std::string> viewIds;
  for (const auto& request : requests) {
    for (auto& id : Tags(request.body, "rum.view_id")) viewIds.push_back(id);
  }
  EXPECT_EQ(viewIds.size(), viewCount);
  EXPECT_EQ(std::set<std::string>(viewIds.begin(), viewIds.end()).size(), viewCount);
  EXPECT_EQ(Tag(requests.back().body, "rum.application_id"), "app-1");
}

TEST_F(RumContextTests, CallbackRunDiscardsRecordsAndLaterHttpRunSendsOnlyNewOnes) {
  LocalHttpServer server;
  auto httpConfig = HttpConfiguration(server);
  Profiler profiler;
  RumSessionContext session{"app-1", "session-1"};
  RumViewValues callbackView{"view-callback", ""};
  RumViewValues httpView{"view-http", ""};
  ASSERT_TRUE(profiler.SetRumSession(&session));
  ASSERT_TRUE(profiler.SetRumView(&callbackView));
  ASSERT_TRUE(profiler.SetRumView(nullptr));

  FinalCallbackState state;
  {
    ProfileExporter callbackRun(
        config.get(), sampleTypes, &profiler, RecordFinalCallback, &state
    );
    ASSERT_TRUE(callbackRun.Initialize());
    EXPECT_EQ(callbackRun.ExportFinal(), FinalExportStatus::Delivered);
    callbackRun.Cleanup();
  }
  ASSERT_TRUE(profiler.SetRumView(&httpView));
  ASSERT_TRUE(profiler.SetRumView(nullptr));
  {
    ProfileExporter httpRun(&httpConfig, sampleTypes, &profiler);
    ASSERT_TRUE(httpRun.Initialize());
    EXPECT_EQ(httpRun.ExportFinal(), FinalExportStatus::Delivered);
    httpRun.Cleanup();
  }

  EXPECT_EQ(state.calls, 1);
  EXPECT_TRUE(server.Error().empty()) << server.Error();
  const auto requests = server.Requests();
  ASSERT_EQ(requests.size(), 1u);
  EXPECT_EQ(Tag(requests[0].body, "rum.application_id"), "app-1");
  EXPECT_EQ(
      Tags(requests[0].body, "rum.view_id"), std::vector<std::string>{"view-http"}
  );
  EXPECT_EQ(requests[0].body.find("view-callback"), std::string::npos);
}
#endif  // DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER
