// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#pragma once
#include "RumContext.h"
#include "SampleValueType.h"
#include "ThreadInfo.h"
#include "pch.h"

// Compact per-sample marker used to attach the "UIHang" label at export time.
// A nonzero hang ID also labels ordinary samples taken during the hang.
// - None:      ordinary sample, no "UIHang" label is emitted
// - Detected:  hang start sample, emitted with "UIHang=true"
// - Recovered: hang end sample, emitted with "UIHang=false"
enum class UiHangSampleKind : uint8_t { None = 0, Detected = 1, Recovered = 2 };

class Sample {
 public:
  static size_t ValuesCount;

 public:
  Sample(
      std::chrono::nanoseconds timestamp,
      std::shared_ptr<ThreadInfo> threadInfo,
      uint64_t* pFrames,
      size_t framesCount
  );

  // let compiler generating the move and copy ctors/assignment operators
  Sample(const Sample&) = default;
  Sample& operator=(const Sample& sample) = default;
  Sample(Sample&& sample) noexcept = default;
  Sample& operator=(Sample&& other) noexcept = default;

  void AddValue(std::int64_t value, size_t index);

  // Static setter for ValuesCount
  static void SetValuesCount(size_t count) { ValuesCount = count; }

  inline std::chrono::nanoseconds GetTimestamp() { return _timestamp; }
  inline std::span<const uint64_t> GetFrames() { return _callstack; }
  inline std::span<const int64_t> GetValues() { return _values; }
  inline std::shared_ptr<ThreadInfo> GetThreadInfo() { return _threadInfo; }

  void SetRumViewContext(RumViewContext&& ctx) { _rumViewContext = std::move(ctx); }
  const RumViewContext& GetRumViewContext() const { return _rumViewContext; }

  uint64_t GetHangId() const { return _hangId; }
  void SetHangId(uint64_t id) { _hangId = id; }

  void SetUiHangSampleKind(UiHangSampleKind kind) { _uiHangSampleKind = kind; }
  UiHangSampleKind GetUiHangSampleKind() const { return _uiHangSampleKind; }

 private:
  std::chrono::nanoseconds _timestamp;
  std::vector<uint64_t> _callstack;
  std::vector<int64_t> _values;
  std::shared_ptr<ThreadInfo> _threadInfo;
  RumViewContext _rumViewContext;
  uint64_t _hangId{0};
  UiHangSampleKind _uiHangSampleKind{UiHangSampleKind::None};
};
