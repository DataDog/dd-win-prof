// Unless explicitly stated otherwise all files in this repository are licensed under
// the Apache 2 License. This product includes software developed at Datadog
// (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../dd-win-prof/CpuTimeProvider.h"
#include "../dd-win-prof/EnvironmentVariables.h"
#include "../dd-win-prof/ProfileExporter.h"
#include "../dd-win-prof/ProfilingConstants.h"
#include "../dd-win-prof/ProfilingSession.h"
#include "../dd-win-prof/RumContext.h"
#include "../dd-win-prof/SamplesCollector.h"
#include "../dd-win-prof/ScopedHandle.h"
#include "../dd-win-prof/StackSamplerLoop.h"
#include "../dd-win-prof/ThreadList.h"
#include "../dd-win-prof/UiHangDetector.h"
#include "../dd-win-prof/UiHangProvider.h"
#include "../dd-win-prof/WalltimeProvider.h"
#include "pch.h"

namespace {
// Calls received by the fake components, in their order.
using Events = std::vector<std::string>;

Events Join(std::initializer_list<Events> parts) {
  Events joined;
  for (const Events& part : parts) {
    joined.insert(joined.end(), part.begin(), part.end());
  }
  return joined;
}

std::string Call(const char* name, const char* flag, bool value) {
  return std::string(name) + "(" + flag + "=" + (value ? "1" : "0") + ")";
}

// How a fake call fails. A fault is consumed by the first call it applies to.
enum class Fault { None, ReturnFalse, Throw, ThrowNonStandard };

bool Trigger(Fault& fault) {
  switch (std::exchange(fault, Fault::None)) {
    case Fault::ReturnFalse:
      return false;
    case Fault::Throw:
      throw std::runtime_error("injected failure");
    case Fault::ThrowNonStandard:
      throw 42;
    default:
      return true;
  }
}

// Create calls only throw: the factory never returns nullptr. MonitorWindowHangs is
// noexcept, so it only returns false.
struct Faults {
  Fault createExporter = Fault::None;
  Fault initializeExporter = Fault::None;
  Fault createCollector = Fault::None;
  Fault startCollector = Fault::None;
  Fault createSampler = Fault::None;
  Fault startSampler = Fault::None;
  Fault monitorWindow = Fault::None;
};

// Reads the providers a component received: if the session released them before the
// component, ASan reports a use after free.
void TouchProviders(const std::vector<ISamplesProvider*>& providers) {
  for (ISamplesProvider* pProvider : providers) {
    if (pProvider != nullptr) {
      static_cast<void>(pProvider->GetName());
    }
  }
}

class FakeExporter final : public IProfileExporter {
 public:
  FakeExporter(Events& events, Fault& initializeFault)
      : _events(events), _initializeFault(initializeFault) {}
  ~FakeExporter() override { _events.push_back("~exporter"); }

  bool Initialize() override {
    _events.push_back("exporter.Initialize");
    return Trigger(_initializeFault);
  }
  bool Add(std::shared_ptr<Sample> const&) override { return true; }
  bool Export() override { return true; }
  FinalExportStatus ExportFinal() noexcept override {
    return FinalExportStatus::Delivered;
  }
  void Cleanup(bool skipExporterCleanup) override {
    _events.push_back(
        Call("exporter.Cleanup", "skipExporterCleanup", skipExporterCleanup)
    );
  }

 private:
  Events& _events;
  Fault& _initializeFault;
};

class FakeCollector final : public ISamplesCollector {
 public:
  FakeCollector(Events& events, Fault& startFault)
      : _events(events), _startFault(startFault) {}
  ~FakeCollector() override {
    TouchProviders(_providers);
    _events.push_back("~collector");
  }

  void Register(ISamplesProvider* pProvider) override {
    _providers.push_back(pProvider);
    _events.push_back(std::string("collector.Register(") + pProvider->GetName() + ")");
  }
  bool Start() override {
    _events.push_back("collector.Start");
    return Trigger(_startFault);
  }
  void Abort() override { _events.push_back("collector.Abort"); }
  std::optional<FinalExportStatus> Stop(bool shutdownOngoing) override {
    _events.push_back(Call("collector.Stop", "shutdownOngoing", shutdownOngoing));
    return FinalExportStatus::Delivered;
  }
  void SignalShutdown() override { _events.push_back("collector.SignalShutdown"); }

 private:
  Events& _events;
  Fault& _startFault;
  std::vector<ISamplesProvider*> _providers;
};

class FakeSampler final : public IStackSamplerLoop {
 public:
  FakeSampler(
      Events& events, Fault& startFault, std::vector<ISamplesProvider*> providers
  )
      : _events(events), _startFault(startFault), _providers(std::move(providers)) {}
  ~FakeSampler() override {
    TouchProviders(_providers);
    _events.push_back("~sampler");
  }

  bool Start() override {
    _events.push_back("sampler.Start");
    return Trigger(_startFault);
  }
  void Stop() override { _events.push_back("sampler.Stop"); }

 private:
  Events& _events;
  Fault& _startFault;
  std::vector<ISamplesProvider*> _providers;
};

class FakeDetector final : public IUiHangDetector {
 public:
  FakeDetector(Events& events, Fault& monitorFault, UiHangProvider* pHangProvider)
      : _events(events), _monitorFault(monitorFault), _providers{pHangProvider} {}
  ~FakeDetector() override {
    TouchProviders(_providers);
    _events.push_back("~detector");
  }

  bool MonitorWindowHangs(HWND, ThreadList*) noexcept override {
    _events.push_back("detector.MonitorWindowHangs");
    return std::exchange(_monitorFault, Fault::None) == Fault::None;
  }
  void DisableCallbackDelivery() noexcept override {
    _events.push_back("detector.DisableCallbackDelivery");
  }
  void Stop() noexcept override { _events.push_back("detector.Stop"); }

 private:
  Events& _events;
  Fault& _monitorFault;
  std::vector<ISamplesProvider*> _providers;
};

// Creates the fakes, records their creation and the arguments they received.
class FakeComponentFactory final : public ISessionComponentFactory {
 public:
  std::unique_ptr<IProfileExporter> CreateExporter(
      Configuration* pConfiguration,
      std::span<const SampleValueType> sampleTypeDefinitions,
      IRumRecordProvider* pRumRecordProvider,
      ProfilingDataCallback callback,
      void* callbackUserData
  ) override {
    events.push_back("CreateExporter");
    Trigger(faults.createExporter);
    exporterConfiguration = pConfiguration;
    sampleTypeCount = sampleTypeDefinitions.size();
    rumRecordProvider = pRumRecordProvider;
    exporterCallback = callback;
    exporterCallbackUserData = callbackUserData;
    return std::make_unique<FakeExporter>(events, faults.initializeExporter);
  }

  std::unique_ptr<ISamplesCollector> CreateCollector(
      Configuration* pConfiguration, IProfileExporter* pExporter
  ) override {
    events.push_back("CreateCollector");
    Trigger(faults.createCollector);
    collectorConfiguration = pConfiguration;
    collectorExporter = pExporter;
    return std::make_unique<FakeCollector>(events, faults.startCollector);
  }

  std::unique_ptr<IStackSamplerLoop> CreateSampler(
      Configuration* pConfiguration,
      ThreadList* pThreadList,
      CpuTimeProvider* pCpuTimeProvider,
      WallTimeProvider* pWallTimeProvider,
      IRumViewContextProvider* pRumViewContextProvider,
      IViewVitalsAccumulator* pViewVitalsAccumulator
  ) override {
    events.push_back("CreateSampler");
    Trigger(faults.createSampler);
    samplerConfiguration = pConfiguration;
    samplerThreadList = pThreadList;
    samplerRumViewContextProvider = pRumViewContextProvider;
    samplerViewVitalsAccumulator = pViewVitalsAccumulator;
    return std::make_unique<FakeSampler>(
        events,
        faults.startSampler,
        std::vector<ISamplesProvider*>{pCpuTimeProvider, pWallTimeProvider}
    );
  }

  std::unique_ptr<IUiHangDetector> CreateUiHangDetector(
      uint64_t sessionId,
      UINT hangProbeMessageId,
      UiHangProvider* pHangProvider,
      IRumViewContextProvider* pRumViewContextProvider,
      WindowsUIHangCallback callback,
      void* userData
  ) override {
    events.push_back("CreateDetector");
    detectorSessionId = sessionId;
    detectorProbeMessageId = hangProbeMessageId;
    detectorRumViewContextProvider = pRumViewContextProvider;
    detectorCallback = callback;
    detectorCallbackUserData = userData;
    return std::make_unique<FakeDetector>(events, faults.monitorWindow, pHangProvider);
  }

  Events events;
  Faults faults;

  Configuration* exporterConfiguration = nullptr;
  size_t sampleTypeCount = 0;
  IRumRecordProvider* rumRecordProvider = nullptr;
  ProfilingDataCallback exporterCallback = nullptr;
  void* exporterCallbackUserData = nullptr;
  Configuration* collectorConfiguration = nullptr;
  IProfileExporter* collectorExporter = nullptr;
  Configuration* samplerConfiguration = nullptr;
  ThreadList* samplerThreadList = nullptr;
  IRumViewContextProvider* samplerRumViewContextProvider = nullptr;
  IViewVitalsAccumulator* samplerViewVitalsAccumulator = nullptr;
  uint64_t detectorSessionId = 0;
  UINT detectorProbeMessageId = 0;
  IRumViewContextProvider* detectorRumViewContextProvider = nullptr;
  WindowsUIHangCallback detectorCallback = nullptr;
  void* detectorCallbackUserData = nullptr;
};

// What Start creates before any thread runs, with every profiler enabled.
const Events kCreated = {
    "CreateExporter",
    "exporter.Initialize",
    "CreateCollector",
    "collector.Register(CpuTimeProvider)",
    "collector.Register(WallTimeProvider)",
    "collector.Register(UiHangProvider)",
    "CreateSampler",
};
const Events kStartedCollector = {"collector.Start"};
const Events kStartedSampler = {"sampler.Start"};
const Events kReleasedSampler = {"sampler.Stop", "~sampler"};
// the remaining samples are discarded, and the exporter is destroyed without cleanup
const Events kDiscardedCollectorAndExporter = {
    "collector.Abort", "~collector", "~exporter"
};

struct Recorder {
  std::atomic<int> callbacks = 0;
  std::atomic<int> finalCallbacks = 0;
};

void DD_WIN_PROF_CALL RecordCallback(const ProfilingData* data, void* userData) {
  auto& recorder = *static_cast<Recorder*>(userData);
  ++recorder.callbacks;
  if (data->is_last != 0) {
    ++recorder.finalCallbacks;
  }
}

void DD_WIN_PROF_CALL IgnoreHangCallback(uint64_t, uint32_t, void*) {}

class ScopedEnvironmentVariable {
 public:
  ScopedEnvironmentVariable(const char* name, const char* value) : _name(name) {
    DWORD size = ::GetEnvironmentVariableA(name, nullptr, 0);
    if (size != 0) {
      _previous.emplace(size, '\0');
      _previous->resize(::GetEnvironmentVariableA(name, _previous->data(), size));
    }
    ::SetEnvironmentVariableA(name, value);
  }
  ~ScopedEnvironmentVariable() {
    ::SetEnvironmentVariableA(_name, _previous ? _previous->c_str() : nullptr);
  }

 private:
  const char* _name;
  std::optional<std::string> _previous;
};

// Owns a message-only window on a monitored thread that stays blocked in a wait, so
// both wall-time wait sampling and UI hang detection observe a hung UI thread.
class HungWindowThread {
 public:
  explicit HungWindowThread(ThreadList& threadList)
      : _ready(::CreateEventW(nullptr, TRUE, FALSE, nullptr)),
        _release(::CreateEventW(nullptr, TRUE, FALSE, nullptr)) {
    if (!_ready.IsValid() || !_release.IsValid()) {
      return;
    }
    _thread = std::thread([this, &threadList] {
      HANDLE hThread = nullptr;
      if (::DuplicateHandle(
              ::GetCurrentProcess(),
              ::GetCurrentThread(),
              ::GetCurrentProcess(),
              &hThread,
              THREAD_ALL_ACCESS,
              FALSE,
              0
          )) {
        _threadId = ::GetCurrentThreadId();
        threadList.AddThread(_threadId, hThread);
        _hWnd = ::CreateWindowExW(
            0,
            L"STATIC",
            nullptr,
            0,
            0,
            0,
            0,
            0,
            HWND_MESSAGE,
            nullptr,
            nullptr,
            nullptr
        );
      }
      ::SetEvent(_ready);
      if (_hWnd != nullptr) {
        ::WaitForSingleObject(_release, INFINITE);
        ::DestroyWindow(_hWnd);
      }
    });
    ::WaitForSingleObject(_ready, INFINITE);
  }

  ~HungWindowThread() {
    if (_release.IsValid()) {
      ::SetEvent(_release);
    }
    if (_thread.joinable()) {
      _thread.join();
    }
  }

  HWND Window() const { return _hWnd; }
  DWORD ThreadId() const { return _threadId; }

 private:
  ScopedHandle _ready;
  ScopedHandle _release;
  HWND _hWnd = nullptr;
  DWORD _threadId = 0;
  std::thread _thread;
};

class ActiveRumView final : public IRumViewContextProvider {
 public:
  bool GetCurrentViewContext(RumViewContext& context) const override {
    context = {"view-id", "view-name"};
    return true;
  }
};

class RecordedViewVitals final : public IViewVitalsAccumulator {
 public:
  bool AccumulateViewVitals(ViewVitalKind kind, int64_t valueNs) override {
    if (kind == ViewVitalKind::WaitTime) {
      if (valueNs > 0) {
        ++positiveWaitSamples;
      } else if (valueNs < 0) {
        ++negativeWaitSamples;
      } else {
        ++zeroWaitSamples;
      }
    }
    return true;
  }

  std::atomic<size_t> positiveWaitSamples = 0;
  std::atomic<size_t> negativeWaitSamples = 0;
  std::atomic<size_t> zeroWaitSamples = 0;
};

template <typename Predicate>
bool WaitUntil(Predicate predicate) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!predicate()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}
}  // namespace

class ProfilingSessionTests : public ::testing::Test {
 protected:
  void SetUp() override {
    _previousValuesCount = Sample::ValuesCount;
    _configuration.ResetToDefaults();
    // no periodic export during a test: only the final export reaches the callback
    _configuration.SetUploadInterval(std::chrono::hours(1));
  }

  void TearDown() override {
    if (_hWnd != nullptr) {
      ::DestroyWindow(_hWnd);
    }
    Sample::SetValuesCount(_previousValuesCount);
  }

  ProfilingSession::ProcessServices Services() {
    return {&_threadList, &_rumViewContext, &_rumRecords, &_viewVitals};
  }

  // The components the DLL runs.
  std::unique_ptr<ProfilingSession> CreateSession(Recorder& recorder) {
    return std::make_unique<ProfilingSession>(
        ++_lastSessionId, _configuration, RecordCallback, &recorder, Services()
    );
  }

  // The fakes of _factory.
  std::unique_ptr<ProfilingSession> CreateFakeSession(
      const Configuration& configuration
  ) {
    return std::unique_ptr<ProfilingSession>(new ProfilingSession(
        ++_lastSessionId,
        configuration,
        NeverCalledCallback,
        &_callbackUserData,
        Services(),
        _factory
    ));
  }
  std::unique_ptr<ProfilingSession> CreateFakeSession() {
    return CreateFakeSession(_configuration);
  }

  // A failed start releases what it created in reverse order. Once it has returned,
  // the session neither stops nor releases anything again.
  void ExpectFailedStart(const Events& expected) {
    auto session = CreateFakeSession();
    EXPECT_FALSE(session->Start());
    EXPECT_FALSE(session->IsRunning());
    EXPECT_EQ(_factory.events, expected);

    session->Stop();
    EXPECT_FALSE(session->MonitorWindowHangs(_fakeWindow, kFakeProbeMessageId));
    session.reset();
    EXPECT_EQ(_factory.events, expected);
  }

  // A message-only window owned by the test thread, which the detector requires to be
  // a monitored thread.
  HWND CreateMonitoredWindow() {
    HANDLE hThread = nullptr;
    if (!::DuplicateHandle(
            ::GetCurrentProcess(),
            ::GetCurrentThread(),
            ::GetCurrentProcess(),
            &hThread,
            THREAD_ALL_ACCESS,
            FALSE,
            0
        )) {
      return nullptr;
    }
    _threadList.AddThread(::GetCurrentThreadId(), hThread);
    _hWnd = ::CreateWindowExW(
        0, L"STATIC", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr
    );
    return _hWnd;
  }

  static UINT ProbeMessageId() {
    return ::RegisterWindowMessageW(dd_win_prof::kHangProbeMessageName);
  }

  static void DD_WIN_PROF_CALL NeverCalledCallback(const ProfilingData*, void*) {
    ADD_FAILURE() << "the fake exporter never calls the profiling callback";
  }

  class NoRumView : public IRumViewContextProvider {
   public:
    bool GetCurrentViewContext(RumViewContext&) const override { return false; }
  };

  class NoRumRecords : public IRumRecordProvider {
   public:
    std::string GetApplicationId() const override { return {}; }
    void ConsumeViewRecords(std::vector<RumViewRecord>& records) override {
      records.clear();
    }
    void ConsumeSessionRecords(std::vector<RumSessionRecord>& records) override {
      records.clear();
    }
    std::string GetCurrentSessionId() const override { return {}; }
  };

  class NoViewVitals : public IViewVitalsAccumulator {
   public:
    bool AccumulateViewVitals(ViewVitalKind, int64_t) override { return true; }
  };

  // only passed to the fake detector
  const HWND _fakeWindow = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1234));
  static constexpr UINT kFakeProbeMessageId = 0xC123;

  size_t _previousValuesCount = 0;
  Configuration _configuration;
  ThreadList _threadList;
  NoRumView _rumViewContext;
  NoRumRecords _rumRecords;
  NoViewVitals _viewVitals;
  int _callbackUserData = 0;
  FakeComponentFactory _factory;
  uint64_t _lastSessionId = 0;
  HWND _hWnd = nullptr;
};

// Real components

TEST_F(ProfilingSessionTests, RealComponentsStopWithOneFinalExport) {
  HWND hWnd = CreateMonitoredWindow();
  ASSERT_NE(hWnd, nullptr);
  Recorder recorder;
  auto session = CreateSession(recorder);

  ASSERT_TRUE(session->Start());
  EXPECT_TRUE(session->IsRunning());
  ASSERT_TRUE(session->MonitorWindowHangs(hWnd, ProbeMessageId()));
  EXPECT_FALSE(session->MonitorWindowHangs(hWnd, ProbeMessageId()));
  session->Stop();
  EXPECT_FALSE(session->IsRunning());
  EXPECT_EQ(recorder.callbacks, 1);
  EXPECT_EQ(recorder.finalCallbacks, 1);

  // a stopped session neither exports nor restarts
  session->Stop();
  EXPECT_FALSE(session->Start());
  EXPECT_FALSE(session->MonitorWindowHangs(hWnd, ProbeMessageId()));
  session.reset();
  EXPECT_EQ(recorder.callbacks, 1);
}

TEST_F(ProfilingSessionTests, RealComponentsOfSequentialSessionsShareOnlyProcessState) {
  HWND hWnd = CreateMonitoredWindow();
  ASSERT_NE(hWnd, nullptr);

  Recorder first;
  auto firstSession = CreateSession(first);
  EXPECT_FALSE(
      firstSession->RegisterWindowsUIHangCallback(IgnoreHangCallback, nullptr)
  );
  EXPECT_FALSE(firstSession->RegisterWindowsUIHangCallback(nullptr, nullptr));
  ASSERT_TRUE(firstSession->Start());
  ASSERT_TRUE(firstSession->RegisterWindowsUIHangCallback(IgnoreHangCallback, nullptr));
  ASSERT_TRUE(firstSession->MonitorWindowHangs(hWnd, ProbeMessageId()));
  // a shutdown stop skips the final export
  firstSession->Stop(true);
  const auto firstId = firstSession->Id();
  firstSession.reset();
  EXPECT_EQ(first.callbacks, 0);

  // fresh detector, workers, shutdown state and exporter with its own callback
  Recorder second;
  auto secondSession = CreateSession(second);
  ASSERT_TRUE(secondSession->Start());
  EXPECT_NE(secondSession->Id(), firstId);
  EXPECT_TRUE(
      secondSession->RegisterWindowsUIHangCallback(IgnoreHangCallback, nullptr)
  );
  EXPECT_TRUE(secondSession->RegisterWindowsUIHangCallback(nullptr, nullptr));
  ASSERT_TRUE(secondSession->MonitorWindowHangs(hWnd, ProbeMessageId()));
  EXPECT_FALSE(
      secondSession->RegisterWindowsUIHangCallback(IgnoreHangCallback, nullptr)
  );
  EXPECT_FALSE(secondSession->RegisterWindowsUIHangCallback(nullptr, nullptr));
  EXPECT_FALSE(secondSession->MonitorWindowHangs(hWnd, ProbeMessageId()));
  secondSession->Stop();

  EXPECT_EQ(second.finalCallbacks, 1);
  EXPECT_EQ(first.callbacks, 0);
}

TEST_F(
    ProfilingSessionTests, RealComponentsStopDuringActiveHangKeepsWaitVitalsNonNegative
) {
  _configuration.SetCpuWallTimeSamplingPeriod(std::chrono::milliseconds(1));
  HungWindowThread hungWindow(_threadList);
  ASSERT_NE(hungWindow.Window(), nullptr);
  auto pUiThread = _threadList.GetThread(hungWindow.ThreadId());
  ASSERT_NE(pUiThread, nullptr);

  ActiveRumView rumView;
  RecordedViewVitals vitals;
  Recorder recorder;
  auto session = std::make_unique<ProfilingSession>(
      ++_lastSessionId,
      _configuration,
      RecordCallback,
      &recorder,
      ProfilingSession::ProcessServices{&_threadList, &rumView, &_rumRecords, &vitals}
  );

  ASSERT_TRUE(session->Start());
  ASSERT_TRUE(WaitUntil([&] { return vitals.positiveWaitSamples.load() > 0; }));
  ASSERT_TRUE(session->MonitorWindowHangs(hungWindow.Window(), ProbeMessageId()));
  ASSERT_TRUE(WaitUntil([&] { return pUiThread->IsHangDetected(); }));

  const size_t suppressedBefore = vitals.zeroWaitSamples.load();
  ASSERT_TRUE(WaitUntil([&] {
    return vitals.zeroWaitSamples.load() > suppressedBefore;
  }));

  session->Stop();

  EXPECT_EQ(vitals.negativeWaitSamples.load(), 0u);
  EXPECT_FALSE(pUiThread->IsHangDetected());
  EXPECT_GT(
      pUiThread->SetLastWaitSampleTimestamp(std::chrono::nanoseconds::zero()),
      std::chrono::nanoseconds::zero()
  );
  EXPECT_EQ(recorder.callbacks, 1);
  EXPECT_EQ(recorder.finalCallbacks, 1);
}

// Start

TEST_F(ProfilingSessionTests, StartCreatesComponentsThenStartsConsumersFirst) {
  auto session = CreateFakeSession();

  ASSERT_TRUE(session->Start());
  EXPECT_TRUE(session->IsRunning());
  EXPECT_EQ(_factory.events, Join({kCreated, kStartedCollector, kStartedSampler}));

  // the components share the session's snapshot of the configuration
  EXPECT_NE(_factory.exporterConfiguration, nullptr);
  EXPECT_NE(_factory.exporterConfiguration, &_configuration);
  EXPECT_EQ(_factory.collectorConfiguration, _factory.exporterConfiguration);
  EXPECT_EQ(_factory.samplerConfiguration, _factory.exporterConfiguration);

  // one value type definition per provider value
  EXPECT_EQ(_factory.sampleTypeCount, Sample::ValuesCount);
  EXPECT_NE(_factory.sampleTypeCount, 0u);

  EXPECT_EQ(_factory.exporterCallback, &NeverCalledCallback);
  EXPECT_EQ(_factory.exporterCallbackUserData, &_callbackUserData);
  EXPECT_EQ(_factory.rumRecordProvider, &_rumRecords);
  EXPECT_NE(_factory.collectorExporter, nullptr);
  EXPECT_EQ(_factory.samplerThreadList, &_threadList);
  EXPECT_EQ(_factory.samplerRumViewContextProvider, &_rumViewContext);
  EXPECT_EQ(_factory.samplerViewVitalsAccumulator, &_viewVitals);
}

TEST_F(ProfilingSessionTests, StartedSessionCannotBeStartedAgain) {
  auto session = CreateFakeSession();
  ASSERT_TRUE(session->Start());
  const Events started = _factory.events;

  EXPECT_FALSE(session->Start());
  EXPECT_TRUE(session->IsRunning());
  EXPECT_EQ(_factory.events, started);
}

TEST_F(ProfilingSessionTests, OnlyEnabledProfilersAreCollected) {
  {
    ScopedEnvironmentVariable cpuDisabled(
        EnvironmentVariables::CpuProfilingEnabled, "0"
    );
    Configuration configuration;
    ASSERT_FALSE(configuration.IsCpuProfilingEnabled());
    auto session = CreateFakeSession(configuration);
    ASSERT_TRUE(session->Start());
  }
  EXPECT_EQ(
      _factory.events,
      Join(
          {{"CreateExporter",
            "exporter.Initialize",
            "CreateCollector",
            "collector.Register(WallTimeProvider)",
            "collector.Register(UiHangProvider)",
            "CreateSampler"},
           kStartedCollector,
           kStartedSampler,
           kReleasedSampler,
           kDiscardedCollectorAndExporter}
      )
  );

  _factory.events.clear();
  {
    ScopedEnvironmentVariable walltimeDisabled(
        EnvironmentVariables::WallTimeProfilingEnabled, "0"
    );
    Configuration configuration;
    ASSERT_FALSE(configuration.IsWallTimeProfilingEnabled());
    auto session = CreateFakeSession(configuration);
    ASSERT_TRUE(session->Start());
  }
  EXPECT_EQ(
      _factory.events,
      Join(
          {{"CreateExporter",
            "exporter.Initialize",
            "CreateCollector",
            "collector.Register(CpuTimeProvider)",
            "collector.Register(UiHangProvider)",
            "CreateSampler"},
           kStartedCollector,
           kStartedSampler,
           kReleasedSampler,
           kDiscardedCollectorAndExporter}
      )
  );
}

// Failed start: one test per failing call

TEST_F(ProfilingSessionTests, ExporterCreationFailureCreatesNothingElse) {
  _factory.faults.createExporter = Fault::Throw;
  ExpectFailedStart({"CreateExporter"});
}

TEST_F(ProfilingSessionTests, ExporterInitializationFailureReleasesExporter) {
  _factory.faults.initializeExporter = Fault::ReturnFalse;
  ExpectFailedStart({"CreateExporter", "exporter.Initialize", "~exporter"});
}

TEST_F(ProfilingSessionTests, CollectorCreationFailureReleasesExporter) {
  _factory.faults.createCollector = Fault::Throw;
  ExpectFailedStart(
      {"CreateExporter", "exporter.Initialize", "CreateCollector", "~exporter"}
  );
}

TEST_F(ProfilingSessionTests, SamplerCreationFailureAbortsCollector) {
  _factory.faults.createSampler = Fault::Throw;
  ExpectFailedStart(Join({kCreated, kDiscardedCollectorAndExporter}));
}

TEST_F(ProfilingSessionTests, CollectorStartFailureReleasesEverything) {
  _factory.faults.startCollector = Fault::ReturnFalse;
  ExpectFailedStart(Join(
      {kCreated, kStartedCollector, kReleasedSampler, kDiscardedCollectorAndExporter}
  ));
}

TEST_F(ProfilingSessionTests, SamplerStartFailureReleasesEverything) {
  _factory.faults.startSampler = Fault::ReturnFalse;
  ExpectFailedStart(Join(
      {kCreated,
       kStartedCollector,
       kStartedSampler,
       kReleasedSampler,
       kDiscardedCollectorAndExporter}
  ));
}

TEST_F(ProfilingSessionTests, StandardExceptionIsCaughtAndRolledBack) {
  _factory.faults.startSampler = Fault::Throw;
  ExpectFailedStart(Join(
      {kCreated,
       kStartedCollector,
       kStartedSampler,
       kReleasedSampler,
       kDiscardedCollectorAndExporter}
  ));
}

TEST_F(ProfilingSessionTests, NonStandardExceptionIsCaughtAndRolledBack) {
  _factory.faults.startSampler = Fault::ThrowNonStandard;
  ExpectFailedStart(Join(
      {kCreated,
       kStartedCollector,
       kStartedSampler,
       kReleasedSampler,
       kDiscardedCollectorAndExporter}
  ));
}

TEST_F(ProfilingSessionTests, FreshSessionStartsAfterFailedStart) {
  _factory.faults.startSampler = Fault::ReturnFalse;
  auto failed = CreateFakeSession();
  ASSERT_FALSE(failed->Start());
  failed.reset();

  _factory.events.clear();
  auto session = CreateFakeSession();
  ASSERT_TRUE(session->Start());
  EXPECT_EQ(_factory.events, Join({kCreated, kStartedCollector, kStartedSampler}));
}

// Stop and destruction

TEST_F(ProfilingSessionTests, StopReleasesInReverseOrderAfterFinalExport) {
  auto session = CreateFakeSession();
  ASSERT_TRUE(session->Start());
  ASSERT_TRUE(session->MonitorWindowHangs(_fakeWindow, kFakeProbeMessageId));
  _factory.events.clear();

  session->Stop();
  EXPECT_FALSE(session->IsRunning());
  const Events stopped = {
      "detector.DisableCallbackDelivery",
      "sampler.Stop",
      "~sampler",
      "detector.Stop",
      "~detector",
      "collector.Stop(shutdownOngoing=0)",
      "~collector",
      "exporter.Cleanup(skipExporterCleanup=0)",
      "~exporter",
  };
  EXPECT_EQ(_factory.events, stopped);

  session->Stop();
  session.reset();
  EXPECT_EQ(_factory.events, stopped);
}

TEST_F(ProfilingSessionTests, ShutdownStopSignalsCollectorFirst) {
  auto session = CreateFakeSession();
  ASSERT_TRUE(session->Start());
  ASSERT_TRUE(session->MonitorWindowHangs(_fakeWindow, kFakeProbeMessageId));
  _factory.events.clear();

  session->Stop(true);
  EXPECT_EQ(
      _factory.events,
      Join(
          {{"detector.DisableCallbackDelivery", "collector.SignalShutdown"},
           kReleasedSampler,
           {"detector.Stop",
            "~detector",
            "collector.Stop(shutdownOngoing=1)",
            "~collector",
            "exporter.Cleanup(skipExporterCleanup=1)",
            "~exporter"}}
      )
  );
}

TEST_F(ProfilingSessionTests, DestructionWithoutStopDiscardsSamples) {
  auto session = CreateFakeSession();
  ASSERT_TRUE(session->Start());
  ASSERT_TRUE(session->MonitorWindowHangs(_fakeWindow, kFakeProbeMessageId));
  _factory.events.clear();

  session.reset();
  EXPECT_EQ(
      _factory.events,
      Join(
          {{"detector.DisableCallbackDelivery"},
           kReleasedSampler,
           {"detector.Stop", "~detector"},
           kDiscardedCollectorAndExporter}
      )
  );
}

// UI hang monitoring

TEST_F(ProfilingSessionTests, MonitorWindowHangsRequiresRunningSession) {
  auto session = CreateFakeSession();
  EXPECT_FALSE(session->MonitorWindowHangs(_fakeWindow, kFakeProbeMessageId));
  EXPECT_TRUE(_factory.events.empty());
}

TEST_F(ProfilingSessionTests, MonitorWindowHangsForwardsProbeAndRumContext) {
  auto session = CreateFakeSession();
  ASSERT_TRUE(session->Start());
  _factory.events.clear();

  ASSERT_TRUE(session->MonitorWindowHangs(_fakeWindow, kFakeProbeMessageId));
  EXPECT_EQ(_factory.events, (Events{"CreateDetector", "detector.MonitorWindowHangs"}));
  EXPECT_EQ(_factory.detectorSessionId, _lastSessionId);
  EXPECT_EQ(_factory.detectorProbeMessageId, kFakeProbeMessageId);
  EXPECT_EQ(_factory.detectorRumViewContextProvider, &_rumViewContext);
}

TEST_F(ProfilingSessionTests, FailedMonitoringReleasesDetectorAndCanBeRetried) {
  auto session = CreateFakeSession();
  ASSERT_TRUE(session->Start());
  _factory.events.clear();

  int original = 0;
  int updated = 0;
  ASSERT_TRUE(session->RegisterWindowsUIHangCallback(IgnoreHangCallback, &original));
  _factory.faults.monitorWindow = Fault::ReturnFalse;
  EXPECT_FALSE(session->MonitorWindowHangs(_fakeWindow, kFakeProbeMessageId));
  EXPECT_EQ(_factory.detectorCallback, IgnoreHangCallback);
  EXPECT_EQ(_factory.detectorCallbackUserData, &original);
  EXPECT_TRUE(session->RegisterWindowsUIHangCallback(nullptr, nullptr));
  ASSERT_TRUE(session->RegisterWindowsUIHangCallback(IgnoreHangCallback, &updated));
  EXPECT_EQ(
      _factory.events,
      (Events{"CreateDetector", "detector.MonitorWindowHangs", "~detector"})
  );

  _factory.events.clear();
  EXPECT_TRUE(session->MonitorWindowHangs(_fakeWindow, kFakeProbeMessageId));
  // a second window is refused without creating a detector
  EXPECT_FALSE(session->MonitorWindowHangs(_fakeWindow, kFakeProbeMessageId));
  EXPECT_EQ(_factory.events, (Events{"CreateDetector", "detector.MonitorWindowHangs"}));
  EXPECT_EQ(_factory.detectorCallback, IgnoreHangCallback);
  EXPECT_EQ(_factory.detectorCallbackUserData, &updated);
  EXPECT_FALSE(session->RegisterWindowsUIHangCallback(IgnoreHangCallback, nullptr));
  EXPECT_FALSE(session->RegisterWindowsUIHangCallback(nullptr, nullptr));
}

TEST_F(ProfilingSessionTests, CallbackIsEditableOnlyUntilMonitoringSucceeds) {
  int original = 0;
  int rejected = 0;
  auto session = CreateFakeSession();
  EXPECT_FALSE(session->RegisterWindowsUIHangCallback(IgnoreHangCallback, &original));
  EXPECT_FALSE(session->RegisterWindowsUIHangCallback(nullptr, nullptr));
  ASSERT_TRUE(session->Start());
  EXPECT_TRUE(session->RegisterWindowsUIHangCallback(nullptr, nullptr));
  EXPECT_FALSE(session->RegisterWindowsUIHangCallback(nullptr, &rejected));
  ASSERT_TRUE(session->RegisterWindowsUIHangCallback(IgnoreHangCallback, nullptr));
  EXPECT_TRUE(session->RegisterWindowsUIHangCallback(nullptr, nullptr));
  EXPECT_TRUE(session->RegisterWindowsUIHangCallback(nullptr, nullptr));
  ASSERT_TRUE(session->RegisterWindowsUIHangCallback(IgnoreHangCallback, &original));
  EXPECT_FALSE(session->RegisterWindowsUIHangCallback(IgnoreHangCallback, &original));
  EXPECT_FALSE(session->RegisterWindowsUIHangCallback(IgnoreHangCallback, &rejected));
  EXPECT_FALSE(session->RegisterWindowsUIHangCallback(nullptr, &rejected));
  ASSERT_TRUE(session->MonitorWindowHangs(_fakeWindow, kFakeProbeMessageId));
  EXPECT_EQ(_factory.detectorCallback, IgnoreHangCallback);
  EXPECT_EQ(_factory.detectorCallbackUserData, &original);
  EXPECT_FALSE(session->RegisterWindowsUIHangCallback(nullptr, nullptr));
  session->Stop();
  EXPECT_FALSE(session->RegisterWindowsUIHangCallback(nullptr, nullptr));
  EXPECT_FALSE(session->RegisterWindowsUIHangCallback(IgnoreHangCallback, &original));

  auto restarted = CreateFakeSession();
  ASSERT_TRUE(restarted->Start());
  ASSERT_TRUE(restarted->MonitorWindowHangs(_fakeWindow, kFakeProbeMessageId));
  EXPECT_EQ(_factory.detectorCallback, nullptr);
  EXPECT_EQ(_factory.detectorCallbackUserData, nullptr);
  EXPECT_FALSE(restarted->RegisterWindowsUIHangCallback(nullptr, nullptr));
  EXPECT_FALSE(restarted->RegisterWindowsUIHangCallback(IgnoreHangCallback, &original));
}
