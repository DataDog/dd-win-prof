// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <thread>

#include "../dd-win-prof/OsSpecificApi.h"
#include "../dd-win-prof/ScopedHandle.h"
#include "../dd-win-prof/StackFrameCollector.h"
#include "pch.h"

namespace {
constexpr DWORD kTimeoutMs = 10000;
constexpr ULONG kDllLoadedReason = 1;  // LDR_DLL_NOTIFICATION_REASON_LOADED
// system modules that the tests do not load otherwise
constexpr const wchar_t* kModuleName = L"dciman32.dll";
constexpr const wchar_t* kVerifyModuleName = L"msacm32.dll";

using LoaderFlagsState = StackFrameCollector::LoaderFlagsState;

// the loader flags state is process-wide
struct LoaderFlagsStateRestorer {
  LoaderFlagsState saved = StackFrameCollector::GetLoaderFlagsState();
  ~LoaderFlagsStateRestorer() { StackFrameCollector::SetLoaderFlagsState(saved); }
};

struct LoaderThreadState {
  std::atomic<DWORD> threadId{0};
  ScopedHandle inLoader{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
  ScopedHandle leaveLoader{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
  ScopedHandle loaded{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
  ScopedHandle exit{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
};

// Runs on the thread that loads the module, while it runs the loader
VOID CALLBACK OnDllNotification(ULONG reason, const void*, PVOID context) {
  auto* pState = static_cast<LoaderThreadState*>(context);
  if ((reason == kDllLoadedReason) && (::GetCurrentThreadId() == pState->threadId)) {
    ::SetEvent(pState->inLoader);
    ::WaitForSingleObject(pState->leaveLoader, kTimeoutMs);
  }
}

struct CaptureResult {
  bool isCaptured = false;
  uint16_t framesCount = 0;
  bool isTruncated = false;
};

CaptureResult CaptureSuspendedStack(
    StackFrameCollector& collector, std::shared_ptr<ThreadInfo>& pThreadInfo
) {
  CaptureResult result;
  CONTEXT seedContext;
  if (!collector.TrySuspendThread(pThreadInfo, seedContext)) {
    return result;
  }
  uint64_t frames[64];
  result.framesCount = 64;
  result.isCaptured = collector.CaptureStack(
      pThreadInfo->GetOsThreadHandle(),
      seedContext,
      frames,
      result.framesCount,
      result.isTruncated
  );
  ::ResumeThread(pThreadInfo->GetOsThreadHandle());
  return result;
}
}  // namespace

// Resolved once, so the sampling paths never call the loader to find them
TEST(StackFrameCollectorTests, NtDllFunctionsAreResolved) {
  ASSERT_TRUE(OsSpecificApi::InitializeNtDllFunctions());
  EXPECT_NE(OsSpecificApi::NtQueryInformationThread, nullptr);
  EXPECT_NE(OsSpecificApi::LdrRegisterDllNotification, nullptr);
  EXPECT_NE(OsSpecificApi::LdrUnregisterDllNotification, nullptr);
}

// The TEB loader flags are clear on a thread that does not run the loader
TEST(StackFrameCollectorTests, LoaderFlagsAreClearOutsideLoader) {
  LoaderFlagsStateRestorer restorer;
  StackFrameCollector::SetLoaderFlagsState(LoaderFlagsState::NotVerified);

  std::thread([] { StackFrameCollector::CheckLoaderFlags(); }).join();

  EXPECT_NE(StackFrameCollector::GetLoaderFlagsState(), LoaderFlagsState::Mismatch);
}

// The DLL notification runs inside the loader, where the TEB loader flags are set
TEST(StackFrameCollectorTests, LoaderFlagsAreVerifiedWhenModuleIsLoaded) {
  ASSERT_EQ(::GetModuleHandleW(kVerifyModuleName), nullptr);
  LoaderFlagsStateRestorer restorer;
  StackFrameCollector::CheckLoaderFlags();
  StackFrameCollector::SetLoaderFlagsState(LoaderFlagsState::NotVerified);

  HMODULE hModule = ::LoadLibraryW(kVerifyModuleName);
  ASSERT_NE(hModule, nullptr);
  ::FreeLibrary(hModule);

  EXPECT_EQ(StackFrameCollector::GetLoaderFlagsState(), LoaderFlagsState::Verified);
}

// After a mismatch, the loader flags cannot tell if a thread runs the loader
TEST(StackFrameCollectorTests, NoStackIsCapturedAfterLoaderFlagsMismatch) {
  LoaderFlagsStateRestorer restorer;
  StackFrameCollector::SetLoaderFlagsState(LoaderFlagsState::Mismatch);

  ScopedHandle exit{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
  std::thread thread([&exit] { ::WaitForSingleObject(exit, kTimeoutMs); });
  HANDLE hThread = nullptr;
  ASSERT_TRUE(
      ::DuplicateHandle(
          ::GetCurrentProcess(),
          thread.native_handle(),
          ::GetCurrentProcess(),
          &hThread,
          0,
          FALSE,
          DUPLICATE_SAME_ACCESS
      )
  );
  auto pThreadInfo = std::make_shared<ThreadInfo>(::GetThreadId(hThread), hThread);
  StackFrameCollector collector;

  CaptureResult result = CaptureSuspendedStack(collector, pThreadInfo);
  ::SetEvent(exit);
  thread.join();

  // suspended, but no frame written
  EXPECT_FALSE(result.isCaptured);
  EXPECT_EQ(result.framesCount, 64);
}

// Unwinding a suspended thread that runs the loader can wait forever for a loader
// lock it holds, so only its current frame is captured.
TEST(StackFrameCollectorTests, StackOfThreadInLoaderIsNotUnwound) {
  ASSERT_EQ(::GetModuleHandleW(kModuleName), nullptr);
  ASSERT_TRUE(OsSpecificApi::InitializeNtDllFunctions());

  LoaderThreadState state;
  PVOID cookie = nullptr;
  ASSERT_EQ(
      OsSpecificApi::LdrRegisterDllNotification(0, OnDllNotification, &state, &cookie),
      0
  );

  HMODULE hModule = nullptr;
  std::thread loaderThread([&state, &hModule] {
    state.threadId = ::GetCurrentThreadId();
    hModule = ::LoadLibraryW(kModuleName);
    ::SetEvent(state.loaded);
    ::WaitForSingleObject(state.exit, kTimeoutMs);
  });
  HANDLE hThread = nullptr;
  ASSERT_TRUE(
      ::DuplicateHandle(
          ::GetCurrentProcess(),
          loaderThread.native_handle(),
          ::GetCurrentProcess(),
          &hThread,
          0,
          FALSE,
          DUPLICATE_SAME_ACCESS
      )
  );
  auto pThreadInfo = std::make_shared<ThreadInfo>(::GetThreadId(hThread), hThread);
  StackFrameCollector collector;

  bool isInLoader =
      (::WaitForSingleObject(state.inLoader, kTimeoutMs) == WAIT_OBJECT_0);
  CaptureResult inLoader;
  if (isInLoader) {
    inLoader = CaptureSuspendedStack(collector, pThreadInfo);
  }
  ::SetEvent(state.leaveLoader);

  bool isLoaded = (::WaitForSingleObject(state.loaded, kTimeoutMs) == WAIT_OBJECT_0);
  CaptureResult afterLoad;
  if (isLoaded) {
    afterLoad = CaptureSuspendedStack(collector, pThreadInfo);
  }
  ::SetEvent(state.exit);
  loaderThread.join();

  OsSpecificApi::LdrUnregisterDllNotification(cookie);
  if (hModule != nullptr) {
    ::FreeLibrary(hModule);
  }

  // the current frame, then the truncation marker
  ASSERT_TRUE(isInLoader);
  EXPECT_TRUE(inLoader.isCaptured);
  EXPECT_EQ(inLoader.framesCount, 2);
  EXPECT_TRUE(inLoader.isTruncated);

  ASSERT_TRUE(isLoaded);
  EXPECT_TRUE(afterLoad.isCaptured);
  EXPECT_GT(afterLoad.framesCount, 2);
  EXPECT_FALSE(afterLoad.isTruncated);
}
