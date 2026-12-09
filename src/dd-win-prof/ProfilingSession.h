// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#pragma once

#include <memory>
#include <span>

#include "Configuration.h"
#include "SampleValueType.h"
#include "dd-win-prof.h"
#include "internal/dd-win-rum-private.h"
#include "pch.h"

class CpuTimeProvider;
class IProfileExporter;
class IRumRecordProvider;
class IRumViewContextProvider;
class ISamplesCollector;
class IStackSamplerLoop;
class IUiHangDetector;
class IViewVitalsAccumulator;
class ThreadList;
class UiHangProvider;
class WallTimeProvider;

// Creates the components of a session. Each method returns a new component or throws:
// it never returns nullptr. Tests provide their own implementation to observe the
// calls and inject failures.
class ISessionComponentFactory {
 public:
  virtual std::unique_ptr<IProfileExporter> CreateExporter(
      Configuration* pConfiguration,
      std::span<const SampleValueType> sampleTypeDefinitions,
      IRumRecordProvider* pRumRecordProvider,
      ProfilingDataCallback callback,
      void* callbackUserData
  ) = 0;
  virtual std::unique_ptr<ISamplesCollector> CreateCollector(
      Configuration* pConfiguration, IProfileExporter* pExporter
  ) = 0;
  virtual std::unique_ptr<IStackSamplerLoop> CreateSampler(
      Configuration* pConfiguration,
      ThreadList* pThreadList,
      CpuTimeProvider* pCpuTimeProvider,
      WallTimeProvider* pWallTimeProvider,
      IRumViewContextProvider* pRumViewContextProvider,
      IViewVitalsAccumulator* pViewVitalsAccumulator
  ) = 0;
  virtual std::unique_ptr<IUiHangDetector> CreateUiHangDetector(
      uint64_t sessionId,
      UINT hangProbeMessageId,
      UiHangProvider* pHangProvider,
      IRumViewContextProvider* pRumViewContextProvider,
      WindowsUIHangCallback callback,
      void* userData
  ) = 0;

 protected:
  ~ISessionComponentFactory() = default;
};

// The mutable resources of one profiling run: one session per successful Start, stopped
// and destroyed by Stop, never reused.
//
// Owned by the session: the configuration and profile-data callback snapshot, the
// pre-monitoring UI hang callback configuration, the providers, the exporter, the
// collector and its workers, the sampler loop and its thread, and the optional UI
// hang detector with its hook and watchdog.
// Not owned (process state on Profiler, outliving every session): ThreadList and its
// ThreadInfo objects, the RUM state, the UI probe message ID and the session ID
// generation. UiHangDetector::_instance is the process-wide active detector; the
// session owns only its own detector.
//
// Start order: providers -> exporter -> collector -> sampler, then the collector
// workers and the sampler thread. A failed Start releases what was created in reverse
// order, without final export or callback.
// Stop order: sampler -> detector -> collector (final export) -> exporter -> providers.
// Every worker is joined before its owner is destroyed.
//
// Not thread-safe: Profiler serializes Start, monitoring, registration and Stop.
class ProfilingSession {
 public:
  // Process state used by the session; it must outlive the session.
  struct ProcessServices {
    ThreadList* threadList = nullptr;
    IRumViewContextProvider* rumViewContextProvider = nullptr;
    IRumRecordProvider* rumRecordProvider = nullptr;
    IViewVitalsAccumulator* viewVitalsAccumulator = nullptr;
  };

  ProfilingSession(
      uint64_t id,
      const Configuration& configuration,
      ProfilingDataCallback callback,
      void* callbackUserData,
      ProcessServices services
  );
  ~ProfilingSession();
  ProfilingSession(const ProfilingSession&) = delete;
  ProfilingSession& operator=(const ProfilingSession&) = delete;

  // Creates and starts every component, or rolls back and returns false. Called once.
  bool Start();
  // At most one successful call per session.
  bool MonitorWindowHangs(HWND hWnd, UINT hangProbeMessageId);
  // Editable only while running and before successful monitoring.
  bool RegisterWindowsUIHangCallback(WindowsUIHangCallback callback, void* userData);
  // Stops every component and runs the final export. Ignored if not running.
  void Stop(bool shutdownOngoing = false);

  uint64_t Id() const { return _id; }
  bool IsRunning() const { return _isRunning; }

 private:
  friend class ProfilingSessionTests;

  ProfilingSession(
      uint64_t id,
      const Configuration& configuration,
      ProfilingDataCallback callback,
      void* callbackUserData,
      ProcessServices services,
      ISessionComponentFactory& factory
  );

  // How TearDown releases the collector and the exporter.
  enum class Release {
    Rollback,      // discard the samples, join the workers
    Stop,          // final export, then exporter cleanup
    ShutdownStop,  // no final export, cleanup that skips the exporter
  };

  bool Prepare();
  bool Activate();
  // Releases the components in stop order.
  void TearDown(Release release);

  const uint64_t _id;
  // never changed: not const only because the components take a mutable pointer
  Configuration _configuration;
  const ProfilingDataCallback _callback;
  void* const _callbackUserData;
  const ProcessServices _services;
  ISessionComponentFactory& _factory;
  bool _hasStarted = false;
  bool _isRunning = false;
  WindowsUIHangCallback _hangCallback = nullptr;
  void* _hangCallbackUserData = nullptr;

  // declared in reverse TearDown order, so that implicit destruction matches it
  std::unique_ptr<CpuTimeProvider> _pCpuTimeProvider;
  std::unique_ptr<WallTimeProvider> _pWallTimeProvider;
  std::unique_ptr<UiHangProvider> _pUiHangProvider;
  std::unique_ptr<IProfileExporter> _pProfileExporter;
  std::unique_ptr<ISamplesCollector> _pSamplesCollector;
  std::unique_ptr<IUiHangDetector> _pUiHangDetector;
  std::unique_ptr<IStackSamplerLoop> _pStackSamplerLoop;
};
