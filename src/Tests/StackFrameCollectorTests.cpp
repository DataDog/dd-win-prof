// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <thread>

#include "../dd-win-prof/ScopedHandle.h"
#include "../dd-win-prof/StackFrameCollector.h"
#include "pch.h"

namespace {
constexpr DWORD kTimeoutMs = 10000;
constexpr ULONG kDllLoadedReason = 1;  // LDR_DLL_NOTIFICATION_REASON_LOADED
// a system module that the tests do not load otherwise
constexpr const wchar_t* kModuleName = L"dciman32.dll";

typedef VOID(CALLBACK* DllNotificationCallback_t)(ULONG, const void*, PVOID);
typedef NTSTATUS(NTAPI* LdrRegisterDllNotification_t)(
    ULONG, DllNotificationCallback_t, PVOID, PVOID*
);
typedef NTSTATUS(NTAPI* LdrUnregisterDllNotification_t)(PVOID);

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

bool CaptureSuspendedStack(
    StackFrameCollector& collector, std::shared_ptr<ThreadInfo>& pThreadInfo
) {
  CONTEXT seedContext;
  if (!collector.TrySuspendThread(pThreadInfo, seedContext)) {
    return false;
  }
  uint64_t frames[64];
  uint16_t framesCount = 64;
  bool isTruncated = false;
  bool isCaptured = collector.CaptureStack(
      pThreadInfo->GetOsThreadHandle(), seedContext, frames, framesCount, isTruncated
  );
  ::ResumeThread(pThreadInfo->GetOsThreadHandle());
  return isCaptured;
}
}  // namespace

// Unwinding a suspended thread that runs the loader can wait forever for a loader
// lock it holds, so its stack is not captured.
TEST(StackFrameCollectorTests, StackOfThreadInLoaderIsNotCaptured) {
  ASSERT_EQ(::GetModuleHandleW(kModuleName), nullptr);
  HMODULE hNtdll = ::GetModuleHandleW(L"ntdll.dll");
  auto registerNotification = reinterpret_cast<LdrRegisterDllNotification_t>(
      ::GetProcAddress(hNtdll, "LdrRegisterDllNotification")
  );
  auto unregisterNotification = reinterpret_cast<LdrUnregisterDllNotification_t>(
      ::GetProcAddress(hNtdll, "LdrUnregisterDllNotification")
  );
  ASSERT_NE(registerNotification, nullptr);
  ASSERT_NE(unregisterNotification, nullptr);

  LoaderThreadState state;
  PVOID cookie = nullptr;
  ASSERT_EQ(registerNotification(0, OnDllNotification, &state, &cookie), 0);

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
  bool isCapturedInLoader = isInLoader && CaptureSuspendedStack(collector, pThreadInfo);
  ::SetEvent(state.leaveLoader);

  bool isLoaded = (::WaitForSingleObject(state.loaded, kTimeoutMs) == WAIT_OBJECT_0);
  bool isCapturedAfterLoad = isLoaded && CaptureSuspendedStack(collector, pThreadInfo);
  ::SetEvent(state.exit);
  loaderThread.join();

  unregisterNotification(cookie);
  if (hModule != nullptr) {
    ::FreeLibrary(hModule);
  }

  ASSERT_TRUE(isInLoader);
  EXPECT_FALSE(isCapturedInLoader);
  ASSERT_TRUE(isLoaded);
  EXPECT_TRUE(isCapturedAfterLoad);
}
