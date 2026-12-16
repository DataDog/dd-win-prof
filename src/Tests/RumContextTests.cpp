// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include <gtest/gtest.h>

#include <sstream>
#include <thread>

#include "../dd-win-prof/ProfileExporter.h"
#include "../dd-win-prof/Profiler.h"
#include "../dd-win-prof/RumContext.h"
#include "internal/dd-win-rum-private.h"
#include "pch.h"

class ProfilerRumContextTest : public ::testing::Test {
 protected:
  void SetUp() override { _profiler = std::make_unique<Profiler>(); }

  void TearDown() override { _profiler.reset(); }

  std::unique_ptr<Profiler> _profiler;
};

TEST_F(ProfilerRumContextTest, SetRumSessionNullEndsSession) {
  RumSessionContext sessionCtx = {};
  sessionCtx.application_id = "app-1";
  sessionCtx.session_id = "S1";
  EXPECT_TRUE(_profiler->SetRumSession(&sessionCtx));

  EXPECT_TRUE(_profiler->SetRumSession(nullptr));
  EXPECT_TRUE(_profiler->GetCurrentSessionId().empty());
}

TEST_F(ProfilerRumContextTest, SetRumSessionNullWithNoSessionIsNoOp) {
  EXPECT_TRUE(_profiler->SetRumSession(nullptr));
  EXPECT_TRUE(_profiler->GetCurrentSessionId().empty());
}

TEST_F(ProfilerRumContextTest, SetRumSessionReturnsFalseOnEmptyAppId) {
  RumSessionContext ctx = {};
  ctx.application_id = "";
  ctx.session_id = "S1";
  EXPECT_FALSE(_profiler->SetRumSession(&ctx));
}

TEST_F(ProfilerRumContextTest, SetRumSessionReturnsFalseOnNullAppId) {
  RumSessionContext ctx = {};
  ctx.application_id = nullptr;
  ctx.session_id = "S1";
  EXPECT_FALSE(_profiler->SetRumSession(&ctx));
}

TEST_F(ProfilerRumContextTest, SetRumSessionReturnsFalseOnEmptySessionId) {
  RumSessionContext ctx = {};
  ctx.application_id = "app-1";
  ctx.session_id = "";
  EXPECT_FALSE(_profiler->SetRumSession(&ctx));
}

TEST_F(ProfilerRumContextTest, SetRumSessionReturnsFalseOnNullSessionId) {
  RumSessionContext ctx = {};
  ctx.application_id = "app-1";
  ctx.session_id = nullptr;
  EXPECT_FALSE(_profiler->SetRumSession(&ctx));
}

TEST_F(ProfilerRumContextTest, AppIdSetOnce) {
  RumSessionContext sessionCtx = {};
  sessionCtx.application_id = "app-1";
  sessionCtx.session_id = "session-1";
  EXPECT_TRUE(_profiler->SetRumSession(&sessionCtx));

  // Same app_id with different session_id should succeed (session is mutable)
  sessionCtx.session_id = "session-2";
  EXPECT_TRUE(_profiler->SetRumSession(&sessionCtx));

  EXPECT_EQ(_profiler->GetApplicationId(), "app-1");
  EXPECT_EQ(_profiler->GetCurrentSessionId(), "session-2");
}

TEST_F(ProfilerRumContextTest, DifferentAppIdRejected) {
  RumSessionContext sessionCtx = {};
  sessionCtx.application_id = "app-1";
  sessionCtx.session_id = "session-1";
  EXPECT_TRUE(_profiler->SetRumSession(&sessionCtx));

  // A different application_id leaves both IDs unchanged.
  RumSessionContext sessionCtx2 = {};
  sessionCtx2.application_id = "app-2";
  sessionCtx2.session_id = "session-1";
  EXPECT_FALSE(_profiler->SetRumSession(&sessionCtx2));

  EXPECT_EQ(_profiler->GetApplicationId(), "app-1");
  EXPECT_EQ(_profiler->GetCurrentSessionId(), "session-1");
}

TEST(RumRecordJsonTests, EmptySessionsKeepCompatibleEnvelope) {
  std::vector<RumSessionRecord> sessions;
  auto json = ProfileExporter::SerializeRumRecordsToJson(sessions);
  EXPECT_EQ(json, "{\"views\":[],\"sessions\":[]}");
}

TEST(RumRecordJsonTests, SessionsOnlyJson) {
  std::vector<RumSessionRecord> sessions = {{1773058870000, 5000, "session-1"}};
  auto json = ProfileExporter::SerializeRumRecordsToJson(sessions);
  EXPECT_EQ(
      json,
      "{\"views\":[]"
      ",\"sessions\":[{\"startClocks\":{\"relative\":0,\"timeStamp\":1773058870000}"
      ",\"duration\":5000"
      ",\"sessionId\":\"session-1\"}]}"
  );
}

TEST(RumRecordJsonTests, ZeroDuration) {
  std::vector<RumSessionRecord> sessions = {{1773058870000, 0, "quick"}};
  auto json = ProfileExporter::SerializeRumRecordsToJson(sessions);
  EXPECT_NE(json.find("\"duration\":0"), std::string::npos);
}

// ---------------------------------------------------------------------------
// EscapeJsonString tests
// ---------------------------------------------------------------------------

TEST(EscapeJsonStringTests, PlainString) {
  std::ostringstream ss;
  ProfileExporter::EscapeJsonString(ss, "hello world");
  EXPECT_EQ(ss.str(), "hello world");
}

TEST(EscapeJsonStringTests, Backslash) {
  std::ostringstream ss;
  ProfileExporter::EscapeJsonString(ss, R"(path\to\file)");
  EXPECT_EQ(ss.str(), R"(path\\to\\file)");
}

TEST(EscapeJsonStringTests, DoubleQuote) {
  std::ostringstream ss;
  ProfileExporter::EscapeJsonString(ss, R"(say "hi")");
  EXPECT_EQ(ss.str(), R"(say \"hi\")");
}

TEST(EscapeJsonStringTests, ControlCharacters) {
  std::ostringstream ss;
  ProfileExporter::EscapeJsonString(ss, "line1\nline2\ttab");
  EXPECT_EQ(ss.str(), "line1\\nline2\\ttab");
}

TEST(EscapeJsonStringTests, LowControlChar) {
  std::ostringstream ss;
  std::string input(1, '\x01');
  ProfileExporter::EscapeJsonString(ss, input);
  EXPECT_EQ(ss.str(), "\\u0001");
}

TEST(EscapeJsonStringTests, EmptyString) {
  std::ostringstream ss;
  ProfileExporter::EscapeJsonString(ss, "");
  EXPECT_EQ(ss.str(), "");
}

// ---------------------------------------------------------------------------
// RumSessionRecord struct tests
// ---------------------------------------------------------------------------

TEST(RumSessionRecordTests, DefaultConstruction) {
  RumSessionRecord record;
  EXPECT_EQ(record.timestamp_ms, 0);
  EXPECT_EQ(record.duration_ms, 0);
  EXPECT_TRUE(record.session_id.empty());
}

TEST(RumSessionRecordTests, ValueInitialization) {
  RumSessionRecord record{1773058870000, 5000, "session-abc"};
  EXPECT_EQ(record.timestamp_ms, 1773058870000);
  EXPECT_EQ(record.duration_ms, 5000);
  EXPECT_EQ(record.session_id, "session-abc");
}

// ---------------------------------------------------------------------------
// Profiler session tracking tests
// ---------------------------------------------------------------------------

TEST_F(ProfilerRumContextTest, SessionIdCanChange) {
  RumSessionContext sessionCtx = {};
  sessionCtx.application_id = "app-1";
  sessionCtx.session_id = "S1";
  EXPECT_TRUE(_profiler->SetRumSession(&sessionCtx));
  EXPECT_EQ(_profiler->GetCurrentSessionId(), "S1");

  sessionCtx.session_id = "S2";
  EXPECT_TRUE(_profiler->SetRumSession(&sessionCtx));
  EXPECT_EQ(_profiler->GetCurrentSessionId(), "S2");
}

TEST_F(ProfilerRumContextTest, SessionIdChangeCompletesRecord) {
  RumSessionContext sessionCtx = {};
  sessionCtx.application_id = "app-1";
  sessionCtx.session_id = "S1";

  auto beforeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch()
  )
                      .count();

  _profiler->SetRumSession(&sessionCtx);
  ::Sleep(50);

  sessionCtx.session_id = "S2";
  _profiler->SetRumSession(&sessionCtx);

  std::vector<RumSessionRecord> records;
  _profiler->ConsumeSessionRecords(records);
  ASSERT_EQ(records.size(), 1u);
  EXPECT_EQ(records[0].session_id, "S1");
  EXPECT_GE(records[0].timestamp_ms, beforeMs);
  EXPECT_GE(records[0].duration_ms, 40);
}

TEST_F(ProfilerRumContextTest, MultipleSessionTransitions) {
  RumSessionContext sessionCtx = {};
  sessionCtx.application_id = "app-1";

  sessionCtx.session_id = "S1";
  _profiler->SetRumSession(&sessionCtx);
  ::Sleep(20);

  sessionCtx.session_id = "S2";
  _profiler->SetRumSession(&sessionCtx);
  ::Sleep(20);

  sessionCtx.session_id = "S3";
  _profiler->SetRumSession(&sessionCtx);

  std::vector<RumSessionRecord> records;
  _profiler->ConsumeSessionRecords(records);
  ASSERT_EQ(records.size(), 2u);
  EXPECT_EQ(records[0].session_id, "S1");
  EXPECT_GT(records[0].duration_ms, 0);
  EXPECT_EQ(records[1].session_id, "S2");
  EXPECT_GT(records[1].duration_ms, 0);
  EXPECT_EQ(_profiler->GetCurrentSessionId(), "S3");
}

TEST_F(ProfilerRumContextTest, ConsumeSessionRecordsEmptyByDefault) {
  std::vector<RumSessionRecord> records;
  _profiler->ConsumeSessionRecords(records);
  EXPECT_TRUE(records.empty());
}

TEST_F(ProfilerRumContextTest, ConsumeSessionRecordsSwapsBuffer) {
  RumSessionContext sessionCtx = {};
  sessionCtx.application_id = "app-1";
  sessionCtx.session_id = "S1";
  _profiler->SetRumSession(&sessionCtx);

  sessionCtx.session_id = "S2";
  _profiler->SetRumSession(&sessionCtx);

  std::vector<RumSessionRecord> records;
  _profiler->ConsumeSessionRecords(records);
  ASSERT_EQ(records.size(), 1u);

  std::vector<RumSessionRecord> records2;
  _profiler->ConsumeSessionRecords(records2);
  EXPECT_TRUE(records2.empty());
}

TEST_F(ProfilerRumContextTest, SameSessionIdDoesNotCreateRecord) {
  RumSessionContext sessionCtx = {};
  sessionCtx.application_id = "app-1";
  sessionCtx.session_id = "S1";
  _profiler->SetRumSession(&sessionCtx);

  EXPECT_TRUE(_profiler->SetRumSession(&sessionCtx));

  std::vector<RumSessionRecord> records;
  _profiler->ConsumeSessionRecords(records);
  EXPECT_TRUE(records.empty());
}

// ---------------------------------------------------------------------------
// End-session tests
// ---------------------------------------------------------------------------

TEST_F(ProfilerRumContextTest, NullSessionCompletesRecords) {
  RumSessionContext sessionCtx = {};
  sessionCtx.application_id = "app-1";
  sessionCtx.session_id = "S1";
  _profiler->SetRumSession(&sessionCtx);

  ::Sleep(50);

  _profiler->SetRumSession(nullptr);

  std::vector<RumSessionRecord> sessionRecords;
  _profiler->ConsumeSessionRecords(sessionRecords);
  ASSERT_EQ(sessionRecords.size(), 1u);
  EXPECT_EQ(sessionRecords[0].session_id, "S1");

  EXPECT_GE(sessionRecords[0].duration_ms, 40);
  EXPECT_TRUE(_profiler->GetCurrentSessionId().empty());
}

TEST_F(ProfilerRumContextTest, NullSessionPreservesAppId) {
  RumSessionContext sessionCtx = {};
  sessionCtx.application_id = "app-1";
  sessionCtx.session_id = "S1";
  EXPECT_TRUE(_profiler->SetRumSession(&sessionCtx));

  _profiler->SetRumSession(nullptr);

  // Same app_id should still be accepted after ending the session
  sessionCtx.session_id = "S2";
  EXPECT_TRUE(_profiler->SetRumSession(&sessionCtx));

  // A different app_id should still be rejected
  RumSessionContext sessionCtx2 = {};
  sessionCtx2.application_id = "app-2";
  sessionCtx2.session_id = "S3";
  EXPECT_FALSE(_profiler->SetRumSession(&sessionCtx2));
}
