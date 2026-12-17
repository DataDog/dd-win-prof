// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2026 Datadog, Inc.

#include "Runtime.h"

#include <chrono>

namespace dd_ui_hang {
DWORD Runtime::Owner(HWND window) noexcept {
  DWORD process = 0;
  const DWORD thread = GetWindowThreadProcessId(window, &process);
  return process == GetCurrentProcessId() ? thread : 0;
}

void Runtime::RemoveTag(HWND window, LPCWSTR tag) noexcept { RemovePropW(window, tag); }

UINT Runtime::RegisterProbe() noexcept {
  return RegisterWindowMessageW(L"Datadog.WindowsUIHangDetector.Probe");
}

HANDLE Runtime::CreateStopEvent() noexcept {
  return CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

HANDLE Runtime::OpenTarget(DWORD threadId) noexcept {
  return OpenThread(SYNCHRONIZE, FALSE, threadId);
}

PTP_WAIT Runtime::CreateExitWait(PTP_WAIT_CALLBACK callback, void* context) noexcept {
  return CreateThreadpoolWait(callback, context, nullptr);
}

HHOOK Runtime::Install(DWORD threadId, HOOKPROC proc) {
  return SetWindowsHookExW(WH_GETMESSAGE, proc, nullptr, threadId);
}

bool Runtime::Remove(HHOOK hook) noexcept { return UnhookWindowsHookEx(hook) != FALSE; }

std::thread Runtime::Launch(
    void (*run)(DDUIHangDetector*), DDUIHangDetector* detector
) {
  return std::thread(run, detector);
}

void Runtime::Signal(HANDLE stop) noexcept { SetEvent(stop); }

DWORD Runtime::Wait(HANDLE stop, DWORD milliseconds) noexcept {
  return WaitForSingleObject(stop, milliseconds);
}

bool Runtime::Post(HWND window, UINT message, Probe probe) noexcept {
  return PostMessageW(
             window, message, probe.generation, static_cast<LPARAM>(probe.sequence)
         ) != FALSE;
}

Timestamp Runtime::Now() noexcept {
  using namespace std::chrono;
  FILETIME time;
  GetSystemTimePreciseAsFileTime(&time);
  const uint64_t ticks =
      (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
  constexpr uint64_t unixEpoch = 116444736000000000ULL;  // 100 ns since 1601
  const auto elapsed =
      duration_cast<nanoseconds>(steady_clock::now().time_since_epoch());
  return {static_cast<uint64_t>(elapsed.count()), (ticks - unixEpoch) * 100};
}
}  // namespace dd_ui_hang
