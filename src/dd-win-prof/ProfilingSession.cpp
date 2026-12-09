// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include "ProfilingSession.h"

#include <utility>

#include "CpuTimeProvider.h"
#include "Log.h"
#include "ProfileExporter.h"
#include "RumContext.h"
#include "SampleValueTypeProvider.h"
#include "SamplesCollector.h"
#include "StackSamplerLoop.h"
#include "ThreadList.h"
#include "UiHangDetector.h"
#include "UiHangProvider.h"
#include "WalltimeProvider.h"
#include "pch.h"

namespace {
void LogFinalStatus(std::optional<FinalExportStatus> finalStatus) {
  if (!finalStatus) {
    return;
  }

  switch (*finalStatus) {
    case FinalExportStatus::Delivered:
      break;
    case FinalExportStatus::LocalWriteFailed:
      Log::Warn(
          "Final profile delivered, but the debug pprof file could not be written"
      );
      break;
    case FinalExportStatus::NotExported:
      Log::Info("Final profile not exported: ", ToString(*finalStatus));
      break;
    default:
      Log::Warn("Final profile was not delivered: ", ToString(*finalStatus));
      break;
  }
}

class DefaultComponentFactory final : public ISessionComponentFactory {
 public:
  std::unique_ptr<IProfileExporter> CreateExporter(
      Configuration* pConfiguration,
      std::span<const SampleValueType> sampleTypeDefinitions,
      IRumRecordProvider* pRumRecordProvider,
      ProfilingDataCallback callback,
      void* callbackUserData
  ) override {
    return std::make_unique<ProfileExporter>(
        pConfiguration,
        sampleTypeDefinitions,
        pRumRecordProvider,
        callback,
        callbackUserData
    );
  }

  std::unique_ptr<ISamplesCollector> CreateCollector(
      Configuration* pConfiguration, IProfileExporter* pExporter
  ) override {
    return std::make_unique<SamplesCollector>(pConfiguration, pExporter);
  }

  std::unique_ptr<IStackSamplerLoop> CreateSampler(
      Configuration* pConfiguration,
      ThreadList* pThreadList,
      CpuTimeProvider* pCpuTimeProvider,
      WallTimeProvider* pWallTimeProvider,
      IRumViewContextProvider* pRumViewContextProvider,
      IViewVitalsAccumulator* pViewVitalsAccumulator
  ) override {
    return std::make_unique<StackSamplerLoop>(
        pConfiguration,
        pThreadList,
        pCpuTimeProvider,
        pWallTimeProvider,
        pRumViewContextProvider,
        pViewVitalsAccumulator
    );
  }

  // the hook is thread-specific, so no DLL hMod
  std::unique_ptr<IUiHangDetector> CreateUiHangDetector(
      uint64_t sessionId,
      UINT hangProbeMessageId,
      UiHangProvider* pHangProvider,
      IRumViewContextProvider* pRumViewContextProvider,
      WindowsUIHangCallback callback,
      void* userData
  ) override {
    return std::make_unique<UiHangDetector>(
        sessionId,
        hangProbeMessageId,
        pHangProvider,
        pRumViewContextProvider,
        callback,
        userData
    );
  }
};
constinit DefaultComponentFactory g_defaultFactory;
}  // namespace

ProfilingSession::ProfilingSession(
    uint64_t id,
    const Configuration& configuration,
    ProfilingDataCallback callback,
    void* callbackUserData,
    ProcessServices services
)
    : ProfilingSession(
          id, configuration, callback, callbackUserData, services, g_defaultFactory
      ) {}

ProfilingSession::ProfilingSession(
    uint64_t id,
    const Configuration& configuration,
    ProfilingDataCallback callback,
    void* callbackUserData,
    ProcessServices services,
    ISessionComponentFactory& factory
)
    : _id(id),
      _configuration(configuration),
      _callback(callback),
      _callbackUserData(callbackUserData),
      _services(services),
      _factory(factory) {}

// No final export: only Stop() exports.
ProfilingSession::~ProfilingSession() { TearDown(Release::Rollback); }

bool ProfilingSession::Start() {
  if (_hasStarted) {
    Log::Warn("A profiling session cannot be restarted: create a new one.");
    return false;
  }
  _hasStarted = true;

  bool success = false;
  try {
    success = Prepare() && Activate();
  } catch (const std::exception& error) {
    Log::Error("Failed to start the profiling session: ", error.what());
  } catch (...) {
    Log::Error("Failed to start the profiling session: non-standard exception.");
  }
  if (!success) {
    TearDown(Release::Rollback);
  }
  _isRunning = success;
  return success;
}

// Creates the components; no thread runs yet.
bool ProfilingSession::Prepare() {
  // ThreadInfo objects live for the lifetime of the process. Clear the previous
  // session's timestamps, hang marker, CPU baseline, and sampler iterators before
  // creating a new sampling loop.
  _services.threadList->ResetProfilingState();
  SampleValueTypeProvider valueTypeProvider;
  _pCpuTimeProvider = std::make_unique<CpuTimeProvider>(valueTypeProvider);
  _pWallTimeProvider = std::make_unique<WallTimeProvider>(valueTypeProvider);
  _pUiHangProvider = std::make_unique<UiHangProvider>(valueTypeProvider);
  auto const& sampleTypeDefinitions = valueTypeProvider.GetValueTypes();
  Sample::SetValuesCount(sampleTypeDefinitions.size());

  _pProfileExporter = _factory.CreateExporter(
      &_configuration,
      sampleTypeDefinitions,
      _services.rumRecordProvider,
      _callback,
      _callbackUserData
  );
  if (!_pProfileExporter->Initialize()) {
    return false;
  }

  _pSamplesCollector =
      _factory.CreateCollector(&_configuration, _pProfileExporter.get());
  if (_configuration.IsCpuProfilingEnabled()) {
    _pSamplesCollector->Register(_pCpuTimeProvider.get());
  }
  if (_configuration.IsWallTimeProfilingEnabled()) {
    _pSamplesCollector->Register(_pWallTimeProvider.get());
  }
  // no configuration needed because enabled only when starting to monitor hang
  _pSamplesCollector->Register(_pUiHangProvider.get());

  _pStackSamplerLoop = _factory.CreateSampler(
      &_configuration,
      _services.threadList,
      _pCpuTimeProvider.get(),
      _pWallTimeProvider.get(),
      _services.rumViewContextProvider,
      _services.viewVitalsAccumulator
  );
  return true;
}

// Starts the consumers before the producer.
bool ProfilingSession::Activate() {
  return _pSamplesCollector->Start() && _pStackSamplerLoop->Start();
}

bool ProfilingSession::MonitorWindowHangs(HWND hWnd, UINT hangProbeMessageId) {
  if (!_isRunning) {
    Log::Warn("The profiling session must be running to monitor window hangs.");
    return false;
  }

  if (_pUiHangDetector != nullptr) {
    Log::Warn("Impossible to monitor more than one window for UI hang detection.");
    return false;
  }

  auto pUiHangDetector = _factory.CreateUiHangDetector(
      _id,
      hangProbeMessageId,
      _pUiHangProvider.get(),
      _services.rumViewContextProvider,
      _hangCallback,
      _hangCallbackUserData
  );
  if (!pUiHangDetector->MonitorWindowHangs(hWnd, _services.threadList)) {
    return false;
  }
  _pUiHangDetector = std::move(pUiHangDetector);
  return true;
}

bool ProfilingSession::RegisterWindowsUIHangCallback(
    WindowsUIHangCallback callback, void* userData
) {
  if (!_isRunning || _pUiHangDetector != nullptr) {
    return false;
  }

  // it is not allowed to register a new callback if one is already registered
  if ((callback != nullptr) && (_hangCallback != nullptr)) {
    return false;
  }

  // it is not allowed to simply change the user data
  if ((callback == nullptr) && (userData != nullptr)) {
    return false;
  }

  _hangCallback = callback;
  _hangCallbackUserData = userData;
  return true;
}

void ProfilingSession::Stop(bool shutdownOngoing) {
  if (!std::exchange(_isRunning, false)) {
    return;
  }

  TearDown(shutdownOngoing ? Release::ShutdownStop : Release::Stop);
}

// Producers stop before the collector and the collector before the exporter it feeds.
// The providers go last: the collector, the sampler and the detector use them.
void ProfilingSession::TearDown(Release release) {
  const bool isStop = (release == Release::Stop) || (release == Release::ShutdownStop);
  const bool shutdownOngoing = (release == Release::ShutdownStop);

  // no periodic export once the process is shutting down
  if (shutdownOngoing) {
    _pSamplesCollector->SignalShutdown();
  }

  // Stop the sampler before the UI hang detector: an active hang must keep
  // suppressing wait samples until sampling ends, and detector teardown resets the
  // UI thread's hang marker and wait timestamp. Until the watchdog exits, any
  // endpoint it processes still attempts both the callback and the sample.
  if (_pStackSamplerLoop != nullptr) {
    _pStackSamplerLoop->Stop();
    _pStackSamplerLoop.reset();
  }

  if (_pUiHangDetector != nullptr) {
    _pUiHangDetector->Stop();
    _pUiHangDetector.reset();
  }

  if (_pSamplesCollector != nullptr) {
    if (isStop) {
      LogFinalStatus(_pSamplesCollector->Stop(shutdownOngoing));
    } else {
      _pSamplesCollector->Abort();
    }
    _pSamplesCollector.reset();
  }

  // the exporter destructor never exports
  if (_pProfileExporter != nullptr) {
    if (isStop) {
      _pProfileExporter->Cleanup(shutdownOngoing);
    }
    _pProfileExporter.reset();
  }

  _pUiHangProvider.reset();
  _pWallTimeProvider.reset();
  _pCpuTimeProvider.reset();
}
