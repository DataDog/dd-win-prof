// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#pragma once

#include <winternl.h>

#include "ThreadInfo.h"
#include "pch.h"

class StackFrameCollector {
 public:
  StackFrameCollector();
  ~StackFrameCollector();

  // for testing purposes
  bool CaptureStack(
      uint32_t threadID, uint64_t* pFrames, uint16_t& framesCount, bool& isTruncated
  );

  // Unwind the (already suspended) thread starting from the provided seed
  // CONTEXT. The seed is expected to come from TrySuspendThread; CaptureStack
  // does not query the thread context itself.
  // NOTE: the context is taken by non-const reference and is MUTATED by
  // RtlVirtualUnwind frame-by-frame during the walk. CONTEXT is ~1.2 KB on
  // x64, so we avoid copying it on every sample by letting the caller's
  // stack-allocated CONTEXT be the working buffer. Callers must not rely on
  // its contents after CaptureStack returns.
  bool CaptureStack(
      HANDLE hThread,
      CONTEXT& seedContext,
      uint64_t* pFrames,
      uint16_t& framesCount,
      bool& isTruncated
  );

  // Suspend the target thread and fetch its CONTEXT in a single GetThreadContext
  // call. The successful GetThreadContext also acts as the synchronization fence
  // required after the asynchronous SuspendThread (see
  // https://devblogs.microsoft.com/oldnewthing/20150205-00/?p=44743).
  // On success, seedContext is populated with CONTEXT_FULL and the caller MUST
  // eventually call ::ResumeThread on the thread.
  bool TrySuspendThread(std::shared_ptr<ThreadInfo> pThreadInfo, CONTEXT& seedContext);

  // The TEB loader flags tell if a thread runs the loader. Their offset is
  // undocumented: after a mismatch, CaptureStack fails for the rest of the process.
  enum class LoaderFlagsState { NotVerified, Verified, Mismatch };

  // Call it from a profiler thread, out of the loader, before a stack capture: checks
  // that the flags are clear on the current thread, registers once the DLL
  // notification that checks they are set in the loader, and logs a mismatch once.
  static void CheckLoaderFlags();
  // The DLL notification must not outlive the module (FreeLibrary)
  static void UnregisterDllNotification();
  static LoaderFlagsState GetLoaderFlagsState();
  // for testing purposes
  static void SetLoaderFlagsState(LoaderFlagsState state);

 private:
  const NT_TIB* GetThreadTib(HANDLE threadHandle);
  bool ValidatePointerInStack(
      DWORD64 pointerValue, DWORD64 stackLimit, DWORD64 stackBase
  );
};
