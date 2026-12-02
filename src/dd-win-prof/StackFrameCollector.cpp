// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include "StackFrameCollector.h"

#include <atomic>

#include "Log.h"
#include "OsSpecificApi.h"
#include "pch.h"

#if !defined(_M_X64)
#error "The TEB offset below and the unwinding code are x64-specific"
#endif

namespace {
using LoaderFlagsState = StackFrameCollector::LoaderFlagsState;

// TEB::SameTebFlags and its LoadOwner and LoaderWorker bits (x64, from the ntdll
// symbols). One of them is set while the thread runs the loader.
constexpr size_t SameTebFlagsOffset = 0x17EE;
constexpr USHORT LoadOwnerFlag = 0x1000;
constexpr USHORT LoaderWorkerFlag = 0x2000;
constexpr USHORT LoaderFlags = LoadOwnerFlag | LoaderWorkerFlag;
constexpr ULONG DllLoadedReason = 1;  // LDR_DLL_NOTIFICATION_REASON_LOADED

std::atomic<LoaderFlagsState> s_loaderFlagsState{LoaderFlagsState::NotVerified};
std::atomic<USHORT> s_mismatchFlags{0};
std::atomic<bool> s_isMismatchInLoader{false};
std::atomic<bool> s_isMismatchLogged{false};
std::atomic<PVOID> s_dllNotificationCookie{nullptr};
std::once_flag s_dllNotificationRegistration;

USHORT GetSameTebFlags(const void* pTeb) {
  return *reinterpret_cast<const USHORT*>(
      reinterpret_cast<const BYTE*>(pTeb) + SameTebFlagsOffset
  );
}

bool IsLoaderThread(const NT_TIB* pThreadTib) {
  return (GetSameTebFlags(pThreadTib) & LoaderFlags) != 0;
}

// Also called inside the loader: no allocation, lock or log
void CheckCurrentThreadLoaderFlags(bool isInLoader) {
  USHORT flags = GetSameTebFlags(::NtCurrentTeb());
  if (((flags & LoaderFlags) != 0) == isInLoader) {
    if (isInLoader) {
      auto notVerified = LoaderFlagsState::NotVerified;
      s_loaderFlagsState.compare_exchange_strong(
          notVerified, LoaderFlagsState::Verified
      );
    }
    return;
  }
  s_mismatchFlags = flags;
  s_isMismatchInLoader = isInLoader;
  s_loaderFlagsState = LoaderFlagsState::Mismatch;
}

// Runs on the thread that loads the module, inside the loader
VOID CALLBACK OnDllNotification(ULONG reason, const void*, PVOID) {
  if (reason == DllLoadedReason) {
    CheckCurrentThreadLoaderFlags(true);
  }
}

void RegisterDllNotification() {
  if ((OsSpecificApi::LdrRegisterDllNotification == nullptr) ||
      (OsSpecificApi::LdrUnregisterDllNotification == nullptr)) {
    return;
  }
  PVOID cookie = nullptr;
  if (OsSpecificApi::LdrRegisterDllNotification(
          0, OnDllNotification, nullptr, &cookie
      ) == 0) {
    s_dllNotificationCookie = cookie;
  }
}
}  // namespace

void StackFrameCollector::CheckLoaderFlags() {
  CheckCurrentThreadLoaderFlags(false);
  std::call_once(s_dllNotificationRegistration, RegisterDllNotification);

  if ((s_loaderFlagsState == LoaderFlagsState::Mismatch) &&
      !s_isMismatchLogged.exchange(true)) {
    Log::Error(
        "TEB loader flags are ",
        std::format("{:#06x}", s_mismatchFlags.load()),
        s_isMismatchInLoader ? " inside the loader (expected one of the "
                             : " outside the loader (expected none of the ",
        std::format("{:#06x}", LoaderFlags),
        " bits): stacks are no longer captured."
    );
  }
}

// Never called from the notification callback
void StackFrameCollector::UnregisterDllNotification() {
  PVOID cookie = s_dllNotificationCookie.exchange(nullptr);
  if (cookie != nullptr) {
    OsSpecificApi::LdrUnregisterDllNotification(cookie);
  }
}

StackFrameCollector::LoaderFlagsState StackFrameCollector::GetLoaderFlagsState() {
  return s_loaderFlagsState;
}

void StackFrameCollector::SetLoaderFlagsState(LoaderFlagsState state) {
  s_loaderFlagsState = state;
}

StackFrameCollector::StackFrameCollector() {}

StackFrameCollector::~StackFrameCollector() {}

bool StackFrameCollector::CaptureStack(
    uint32_t threadID, uint64_t* pFrames, uint16_t& framesCount, bool& isTruncated
) {
  return false;
}

bool StackFrameCollector::CaptureStack(
    HANDLE hThread,
    CONTEXT& seedContext,
    uint64_t* pFrames,
    uint16_t& framesCount,
    bool& isTruncated
) {
  isTruncated = false;
  uint16_t maxFramesCount = framesCount;

  // No GetThreadContext call here: the suspend + fetch already happened in
  // TrySuspendThread. RtlVirtualUnwind mutates `seedContext` as it walks
  // frames; the caller (StackSamplerLoop) does not read it back, so we avoid
  // the ~1.2 KB-per-sample copy that a const-ref + local snapshot would cost.

  // without trusted loader flags, unwinding a thread in the loader could deadlock
  if (s_loaderFlagsState == LoaderFlagsState::Mismatch) {
    return false;
  }

  // Get thread stack limits:
  DWORD64 stackLimit = 0;
  DWORD64 stackBase = 0;
  const NT_TIB* pThreadTib = GetThreadTib(hThread);
  if (pThreadTib != nullptr) {
    // A thread that maps or unmaps a module can hold the lock taken by
    // RtlLookupFunctionEntry(): unwinding it while it is suspended would deadlock.
    // Only its current frame is kept, followed by the truncation marker.
    if (IsLoaderThread(pThreadTib)) {
      if (maxFramesCount < 2) {
        return false;
      }
      pFrames[0] = seedContext.Rip;
      pFrames[1] = 0;
      framesCount = 2;
      isTruncated = true;
      return true;
    }
    stackBase = reinterpret_cast<DWORD64>(pThreadTib->StackBase);
    stackLimit = reinterpret_cast<DWORD64>(pThreadTib->StackLimit);
  }

  uint64_t imageBaseAddress = 0;
  UNWIND_HISTORY_TABLE historyTable;
  ::RtlZeroMemory(&historyTable, sizeof(UNWIND_HISTORY_TABLE));
  historyTable.Search = TRUE;

  void* pHandlerData = nullptr;
  DWORD64 establisherFrame = 0;
  const PKNONVOLATILE_CONTEXT_POINTERS pNonVolatileContextPtrsIsNull = nullptr;
  RUNTIME_FUNCTION* pFunctionTableEntry;

  framesCount = 0;
  do {
    if (framesCount >= maxFramesCount) {
      isTruncated = true;
      break;
    }
    pFrames[framesCount++] = seedContext.Rip;

    __try {
      // Sometimes, we could hit an access violation, so catch it and just return.
      // We want to prevent this from killing the application
      pFunctionTableEntry =
          ::RtlLookupFunctionEntry(seedContext.Rip, &imageBaseAddress, &historyTable);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
    }

    // RtlLookupFunctionEntry() may try to acquire global locks. The
    // StackSamplerLoopManager should detect it and resume the target thread, which will
    // eventually allow the lookup to complete. In such case, the stack is invalid. Give
    // up:
    // TODO: no need to handle this case for the POC - look at StackSamplerLoopManager
    // implementation for more details

    if (nullptr == pFunctionTableEntry) {
      // So, we have a leaf function on the top of the stack. The calling convention
      // rules imply:
      //     a) No RUNTIME_FUNCTION entry => Leaf function => this function does not
      //     modify stack b) RSP points to the top of the stack and
      //        the address it points to contains the return pointer from this leaf
      //        function.
      // So, we unwind one frame manually:
      //     1) Perform a virtual return:
      //         - The value at the top of the stack is the return address of this
      //         frame.
      //           That value needs to be written to the virtual instruction pointer
      //           register (RIP)
      //         - To access that value, we dereference the virtual stack register RSP,
      //           which contains the address of the logical top of the stack
      //     2) Perform a virtual stack pop to account for the value we just used from
      //     the stack:
      //         - Remember that x64 stack grows physically downwards.
      //         - So, add 8 bytes (=64 bits = sizeof(pointer)) to the virtual stack
      //         register RSP
      //
      __try {
        // FIX: For a customer using the SentinelOne solution, it was not possible to
        // walk the stack
        //      of a thread so RSP was not valid
        seedContext.Rip = *reinterpret_cast<uint64_t*>(seedContext.Rsp);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
      }

      seedContext.Rsp += 8;
    } else {
      // So, pFunctionTableEntry is not NULL. Unwind one frame.
      __try {
        // Sometimes, we could hit an access violation, so catch it and jus return.
        // We want to prevent this from killing the main application
        // Maybe cause by an incomplete context.
        ::RtlVirtualUnwind(
            UNW_FLAG_NHANDLER,
            imageBaseAddress,
            seedContext.Rip,
            pFunctionTableEntry,
            &seedContext,
            &pHandlerData,
            &establisherFrame,
            pNonVolatileContextPtrsIsNull
        );
      } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
      }

      // RtlVirtualUnwind() may try to acquire global locks. The StackSamplerLoopManager
      // should detect it and resume the target thread, which will eventually allow the
      // unwind to complete. In such case, the stack is invalid. Give up:
      // TODO: no need to handle this case for the POC - look at StackSamplerLoopManager
      // implementation for more details

      // Sanity checks:
      if (!ValidatePointerInStack(establisherFrame, stackLimit, stackBase)) {
        return false;
      }
    }

    if (!ValidatePointerInStack(seedContext.Rsp, stackLimit, stackBase)) {
      return false;
    }

  } while (seedContext.Rip != 0);

  return true;
}

bool StackFrameCollector::TrySuspendThread(
    std::shared_ptr<ThreadInfo> pThreadInfo, CONTEXT& seedContext
) {
  HANDLE hThread = pThreadInfo->GetOsThreadHandle();
  DWORD suspendCount = ::SuspendThread(hThread);
  if (suspendCount == static_cast<DWORD>(-1)) {
    // We wanted to suspend, but it resulted in error.
    // This can happen when the thread died after we called LoopNext()
    // Give up.

    return false;
  }

  // if suspendCount > 0, it means that we are not the only one who suspended the
  // thread. Might be a debugger or a different profiler. Assuming that we do correct
  // suspension management (and we have biger problems if we do not), this should be
  // benign.

  // SuspendThread is asynchronous; the kernel only guarantees the thread is fully
  // stopped once we have observed its register state. We need the CONTEXT anyway
  // as the unwind seed, so fetch it here with CONTEXT_FULL. This single
  // GetThreadContext call serves as both the suspend fence and the seed for
  // CaptureStack, replacing the previous double-fetch (one CONTEXT_INTEGER fence
  // + one CONTEXT_FULL seed).
  // https://devblogs.microsoft.com/oldnewthing/20150205-00/?p=44743
  seedContext.ContextFlags = CONTEXT_FULL;
  if (::GetThreadContext(hThread, &seedContext)) {
    return true;
  }

  // The thread might have exited or being terminated
  // Same as in the CLR:
  // https://sourcegraph.com/github.com/dotnet/runtime/-/blob/src/coreclr/vm/threadsuspend.cpp?L272
  ::ResumeThread(hThread);

  return false;
}

bool StackFrameCollector::ValidatePointerInStack(
    DWORD64 pointerValue, DWORD64 stackLimit, DWORD64 stackBase
) {
  // Validate that the establisherFrame 8-byte aligned:
  if (0 != (0x7 & pointerValue)) {
    return false;
  }

  // Validate stack limits. Attention! This may not apply to kernel frames / DPC stacks
  // (http://www.nynaeve.net/?p=106):
  if ((stackLimit != 0 || stackBase != 0) &&
      (pointerValue < stackLimit || stackBase <= pointerValue)) {
    // Remember that stack grows downwards, i.e. stackLimit <= stackBase.
    return false;
  }

  return true;
}

constexpr THREADINFOCLASS ThreadInfoClass_ThreadBasicInformation =
    static_cast<THREADINFOCLASS>(0x0);
typedef struct _THREAD_BASIC_INFORMATION {
  NTSTATUS ExitStatus;
  PVOID TebBaseAddress;
  CLIENT_ID ClientId;
  KAFFINITY AffinityMask;
  KPRIORITY Priority;
  KPRIORITY BasePriority;
} THREAD_BASIC_INFORMATION, *PTHREAD_BASIC_INFORMATION;

// The TEB starts with the NT_TIB
const NT_TIB* StackFrameCollector::GetThreadTib(HANDLE threadHandle) {
  // Called while the target thread is suspended: a loader function such as
  // GetModuleHandle() here would deadlock if the thread holds a loader lock.
  if (OsSpecificApi::NtQueryInformationThread == nullptr) {
    return nullptr;
  }
  THREAD_BASIC_INFORMATION threadBasicInfo;
  ULONG threadInfoResultSize;
  bool hasThreadInfo =
      (0 == OsSpecificApi::NtQueryInformationThread(
                threadHandle,
                ThreadInfoClass_ThreadBasicInformation,
                &threadBasicInfo,
                sizeof(THREAD_BASIC_INFORMATION),
                &threadInfoResultSize
            ));
  hasThreadInfo =
      hasThreadInfo && (threadInfoResultSize <= sizeof(THREAD_BASIC_INFORMATION));
  if (!hasThreadInfo) {
    return nullptr;
  }

  return static_cast<const NT_TIB*>(threadBasicInfo.TebBaseAddress);
}
