// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2026 Datadog, Inc.

#pragma once

#include <thread>

#include "ProbeState.h"

namespace dd_ui_hang {
// Tests override individual Windows operations to force failures and interleavings.
struct Runtime {
  virtual ~Runtime() = default;
  virtual DWORD Owner(HWND window) noexcept;
  virtual void RemoveTag(HWND window, LPCWSTR tag) noexcept;
  virtual UINT RegisterProbe() noexcept;
  virtual HANDLE CreateStopEvent() noexcept;
  virtual HANDLE OpenTarget(DWORD threadId) noexcept;
  virtual PTP_WAIT CreateExitWait(PTP_WAIT_CALLBACK callback, void* context) noexcept;
  virtual HHOOK Install(DWORD threadId, HOOKPROC proc);
  virtual bool Remove(HHOOK hook) noexcept;
  virtual std::thread Launch(
      void (*run)(DDUIHangDetector*), DDUIHangDetector* detector
  );
  virtual void Signal(HANDLE stop) noexcept;
  virtual DWORD Wait(HANDLE stop, DWORD milliseconds) noexcept;
  virtual bool Post(HWND window, UINT message, Probe probe) noexcept;
  virtual Timestamp Now() noexcept;
};

DDUIHangResult Create(
    HWND window,
    DDUIHangCallback callback,
    void* context,
    DDUIHangDetector** detector,
    Runtime& runtime
) noexcept;
}  // namespace dd_ui_hang
