// Copyright 2026 Datadog, Inc. SPDX-License-Identifier: Apache-2.0
#include "Log.h"
#include "StandaloneHttpExporter.h"

namespace dd_win_prof {

std::unique_ptr<StandaloneHttpExporter> CreateStandaloneHttpExporter(
    const StandaloneHttpExporterConfig&
) {
  Log::Error(
      "Standalone HTTP exporter is disabled in this build "
      "(built with DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER=OFF)"
  );
  return nullptr;
}

}  // namespace dd_win_prof
