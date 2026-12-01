// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include "SamplesCollector.h"

#include <exception>
#include <utility>

#include "Configuration.h"
#include "Log.h"
#include "OpSysTools.h"
#include "pch.h"

SamplesCollector::SamplesCollector(
    Configuration* pConfiguration,
    IProfileExporter* exporter,
    ThreadFactory threadFactory
)
    : _uploadInterval(pConfiguration->GetUploadInterval()),
      _threadFactory(std::move(threadFactory)),
      _exporter(exporter) {
  if (_threadFactory == nullptr) {
    _threadFactory = [](std::function<void()> routine) {
      return std::thread(std::move(routine));
    };
  }
}

// no final export: Stop() is responsible for it
SamplesCollector::~SamplesCollector() { Abort(); }

void SamplesCollector::Register(ISamplesProvider* samplesProvider) {
  _samplesProviders.push_front(std::make_pair(samplesProvider, 0));
}

bool SamplesCollector::Start() {
  std::lock_guard lock(_lifecycleMutex);

  if (_hasStarted || IsStopRequested()) {
    Log::Warn("SamplesCollector cannot be restarted: create a new instance.");
    return false;
  }
  _hasStarted = true;

  // workers block in their first wait until both are created
  std::unique_lock startupLock(_stopMutex);
  auto rollback = [&] {
    // roll back without collecting or exporting
    _isStopRequested = true;
    startupLock.unlock();
    StopWorkers();
  };
  try {
    _workerThread = _threadFactory([this] {
      OpSysTools::SetNativeThreadName(WorkerThreadName);
      while (!WaitForStop(CollectingPeriod)) {
        CollectSamples(_samplesProviders);
      }
    });
    _exporterThread = _threadFactory([this, uploadInterval = _uploadInterval] {
      OpSysTools::SetNativeThreadName(ExporterThreadName);
      // no periodic export once shutdown is signaled
      while (!WaitForStop(uploadInterval) && !IsShutdownReceived()) {
        Export();
      }
    });
  } catch (const std::exception& error) {
    rollback();
    Log::Error("Failed to create a SamplesCollector thread: ", error.what());
    return false;
  } catch (...) {
    rollback();
    Log::Error("Failed to create a SamplesCollector thread: non-standard exception.");
    return false;
  }
  _isRunning = true;
  return true;
}

void SamplesCollector::Abort() {
  std::lock_guard lock(_lifecycleMutex);
  _isRunning = false;
  StopWorkers();
}

std::optional<FinalExportStatus> SamplesCollector::Stop(bool shutdownOngoing) {
  std::lock_guard lock(_lifecycleMutex);

  if (shutdownOngoing) {
    SignalShutdown();
  }

  StopWorkers();

  if (!std::exchange(_isRunning, false)) {
    return std::nullopt;
  }

  if (IsShutdownReceived()) {
    Log::Info("SamplesCollector::Stop() - Skipping final export due to shutdown");
    // Still collect samples for potential debug output, but don't export via HTTP
    CollectSamples(_samplesProviders);
    // exporting at this point will PANIC.
    // libdatadog asks for a thread to be created, and the OS says NO.
    return std::nullopt;
  }
  // Normal stop - collect samples and export
  CollectSamples(_samplesProviders);
  return ExportFinal();
}

void SamplesCollector::StopWorkers() {
  {
    std::lock_guard lock(_stopMutex);
    _isStopRequested = true;
  }
  _stopCondition.notify_all();

  // producer first, then consumer
  JoinWorker(_workerThread);
  JoinWorker(_exporterThread);
}

void SamplesCollector::JoinWorker(std::thread& thread) {
  if (!thread.joinable()) {
    return;
  }

  if (thread.get_id() == std::this_thread::get_id()) {
    Log::Error("A SamplesCollector thread cannot stop its own collector.");
    std::terminate();
  }
  try {
    thread.join();
  } catch (const std::exception& e) {
    Log::Error("Failed to join a SamplesCollector thread: ", e.what());
    std::terminate();
  }
}

bool SamplesCollector::WaitForStop(std::chrono::nanoseconds timeout) {
  std::unique_lock lock(_stopMutex);
  return _stopCondition.wait_for(lock, timeout, [this] { return _isStopRequested; });
}

bool SamplesCollector::IsStopRequested() {
  std::lock_guard lock(_stopMutex);
  return _isStopRequested;
}

void SamplesCollector::Export() {
  bool success = false;

  try {
    std::lock_guard lock(_exportLock);

    Log::Debug("Collected samples per provider:");
    for (auto& samplesProvider : _samplesProviders) {
      auto name = samplesProvider.first->GetName();
      Log::Debug("  ", name, " : ", samplesProvider.second);
      samplesProvider.second = 0;
    }

    success = _exporter->Export();
  } catch (std::exception const& ex) {
    Log::Error("An exception occurred during export: ", ex.what());
  }
}

FinalExportStatus SamplesCollector::ExportFinal() {
  std::lock_guard lock(_exportLock);
  return _exporter->ExportFinal();
}

bool SamplesCollector::IsShutdownReceived() const {
  return _shutdownReceived.load(std::memory_order_acquire);
}

void SamplesCollector::CollectSamples(
    std::forward_list<std::pair<ISamplesProvider*, uint64_t>>& samplesProviders
) {
  for (auto& samplesProvider : samplesProviders) {
    try {
      std::lock_guard lock(_exportLock);

      std::vector<Sample> samples;
      auto count = samplesProvider.first->MoveSamples(samples);
      samplesProvider.second += count;

      // iterate on each sample and add it to the exporter
      for (auto& sample : samples) {
        auto samplePtr = std::make_shared<Sample>(std::move(sample));
        _exporter->Add(samplePtr);
      }
    } catch (std::exception const& ex) {
      Log::Error("An exception occurred while collecting samples: ", ex.what());
    }
  }
}

void SamplesCollector::SignalShutdown() {
  _shutdownReceived.store(true, std::memory_order_release);
}
