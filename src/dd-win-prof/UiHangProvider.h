// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#pragma once

#include "CollectorBase.h"
#include "SampleValueTypeProvider.h"
#include "pch.h"

class UiHangProvider : public CollectorBase {
 public:
  UiHangProvider(SampleValueTypeProvider& valueTypeProvider);

  inline void Add(
      Sample&& sample, std::chrono::nanoseconds hangDuration, bool hang, uint64_t hangId
  ) {
    auto offsets = GetValueOffsets();
    sample.AddValue(hangDuration.count(), offsets[0]);

    // the "UIHang" label (true/false) is attached at export time in ProfileExporter
    sample.SetHangId(hangId);
    sample.SetUiHangSampleKind(
        hang ? UiHangSampleKind::Detected : UiHangSampleKind::Recovered
    );

    CollectorBase::Add(std::move(sample));
  }

  static std::vector<SampleValueType> SampleTypeDefinitions;
};
