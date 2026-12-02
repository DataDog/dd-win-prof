// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#pragma once

#include <winternl.h>

#include "pch.h"

namespace OsSpecificApi {
typedef NTSTATUS(WINAPI* NtQueryInformationThread_)(HANDLE, int, PVOID, ULONG, PULONG);
typedef VOID(CALLBACK* DllNotificationCallback_)(ULONG, const void*, PVOID);
typedef NTSTATUS(NTAPI* LdrRegisterDllNotification_)(
    ULONG, DllNotificationCallback_, PVOID, PVOID*
);
typedef NTSTATUS(NTAPI* LdrUnregisterDllNotification_)(PVOID);

extern NtQueryInformationThread_ NtQueryInformationThread;
extern LdrRegisterDllNotification_ LdrRegisterDllNotification;
extern LdrUnregisterDllNotification_ LdrUnregisterDllNotification;

// Resolves the ntdll functions above, once. Call it before any profiler thread starts:
// the sampling paths call NtQueryInformationThread while a thread is suspended, where
// a loader call could deadlock. Fails if NtQueryInformationThread is missing.
bool InitializeNtDllFunctions();

std::chrono::milliseconds GetThreadCpuTime(HANDLE hThread);

//    isRunning,        cpu time          , failed
std::tuple<bool, std::chrono::milliseconds, bool> IsRunning(HANDLE hThread);

//    isRunning,  wait reason,        failed
std::tuple<bool, ULONG, bool> IsWaiting(HANDLE hThread);

uint32_t GetProcessorCount();

std::string GetCpuVendor();
std::string GetCpuModel();
std::string GetCpuArchitecture();
bool GetGpuFromRegistry(
    int device,
    std::string& driverDesc,
    std::string& driverVersion,
    std::string& driverDate,
    std::string& gpuName,
    std::string& gpuChip,
    uint64_t& gpuRam
);
bool GetCpuCores(int& physicalCores, int& logicalCores);
bool GetMemoryInfo(uint64_t& totalPhys, uint64_t& availPhys, uint32_t& memoryLoad);
}  // namespace OsSpecificApi
