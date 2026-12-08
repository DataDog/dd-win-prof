// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#pragma once

#include <cassert>

// Only the thread delivering an SDK callback must not take the lifecycle lock.
class SdkCallbackScope {
 public:
  SdkCallbackScope() noexcept {
    assert(!_active && "SDK callbacks do not nest");
    _active = true;
  }
  ~SdkCallbackScope() { _active = false; }
  SdkCallbackScope(const SdkCallbackScope&) = delete;
  SdkCallbackScope& operator=(const SdkCallbackScope&) = delete;

  static bool IsActive() noexcept { return _active; }

 private:
  inline static thread_local bool _active = false;
};
