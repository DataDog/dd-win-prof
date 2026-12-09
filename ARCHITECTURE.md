# dd-win-prof

> **⚠️ EARLY VERSION WARNING**
> 
> This is an early version of the Windows profiler and is **not recommended for production use**. 
> The software is provided as-is for evaluation and development purposes only.
> 
> **Use in production environments at your own risk.** Please thoroughly test in your specific 
> environment before considering any production deployment.

## Architecture Overview

This is a Windows native profiler that performs CPU sampling and exports profiles to Datadog. The profiler is implemented as a DLL that hooks into the target process and periodically samples cpu-bound threads stack.

### Entry Point and Initialization

**`dllmain.cpp`** - Main DLL entry point
- Hooks into process/thread lifecycle events (`DLL_PROCESS_ATTACH`, `DLL_THREAD_ATTACH`, etc.)
- Creates the singleton `Profiler` instance on process attach
- Automatically tracks new threads as they are created
- Manages thread cleanup on thread detach

**`dd-win-prof.cpp/.h`** - Public external API for applications to control profiling
- Exports `SetupProfiler()`, `StartProfiler()` and `StopProfiler()` functions for controlling the profiler
- Supports multiple sequential profiling sessions in one process (`Start` → optional UI-hang monitoring → `Stop` → `Start` again)
- Rejects repeated starts, monitoring outside a running session, multiple monitored windows in one session, and stops without a running session
- Exports `EnterView()` and `LeaveCurrentView()` for RUM view navigation

**`include/internal/dd-win-rum-private.h`** - SDK-internal API shipped for dependency consumers
- Exports `SetupProfilingDataCallback()` for SDK-managed profile delivery
- Exports `RegisterWindowsUIHangCallback()` for UI hang detection and recovery notifications
- Exports `SetRumSession()` and `SetRumView()` for fine-grained RUM context management
- Pass `nullptr` to `SetRumSession()` to end the current session

### Core Profiler Management

**`Profiler.cpp/.h`** - Central coordinator and singleton
- The singleton is process-scoped; each start/stop pair creates and destroys a separate profiling session
- Serializes lifecycle operations and resets process-scoped thread sampling state between sessions
- Owns the process state: committed configuration, callback registration, `ThreadList`, RUM state, UI probe message ID, and at most one running `ProfilingSession`
- Handles profiler startup/shutdown sequences

**`ProfilingSession.cpp/.h`** - The components of one run, created by Start and destroyed by Stop
- Owns the configuration, profile-data callback snapshot, UI hang callback configuration, providers, `ProfileExporter`, `SamplesCollector`, `StackSamplerLoop`, and optional `UiHangDetector`
- Start creates providers, exporter, collector and sampler, then starts the collector workers and the sampler thread; a failure releases them in reverse order without final export
- Stop order: sampler, UI hang detector, collector with the final export, exporter, providers. An active hang therefore suppresses wait accounting until sampling ends.

### Thread Management

**`ThreadList.cpp/.h`** - Thread registry and iteration
- Maintains a list of active threads (`std::vector<std::shared_ptr<ThreadInfo>>`)
- Provides thread iteration with multiple concurrent iterators
- Thread-safe operations with recursive mutex

**`ThreadInfo.cpp/.h`** - Per-thread state tracking
- Stores thread ID, OS handle, name, CPU consumption, and timestamps
- Stores the atomic current hang ID (zero when responsive). The detector publishes it at detection and clears it on acknowledgement or teardown. The sampler snapshots it once per thread sample.
- Tracks CPU usage over time for delta calculations
- Manages walltime sampling timestamps (WIP)
- Uses `ScopedHandle` for automatic handle cleanup

### Stack Sampling Engine

**`StackSamplerLoop.cpp/.h`** - Main sampling thread ("DD_StackSampler")
- Runs at configurable frequency (default: every 10ms)
- `Stop()` wakes the wait for the next iteration immediately and joins the thread; an instance runs at most once, so each profiling session creates a new loop
- Implements CPU-based sampling strategy:
  - Only samples threads currently consuming CPU or about to run
  - Limits concurrent sampling to number of logical cores
  - Detects and prevents CPU time overlap
- Coordinates with `StackFrameCollector` for call stack capture
- Integrates with `CpuTimeProvider` for sample storage

**`StackFrameCollector.cpp/.h`** - 64-bit stack walking
- Suspends/resumes target threads safely for stack capture
- Performs Windows-specific stack unwinding using `RtlVirtualUnwind` API
- Validates stack pointers and handles exceptions
- Captures up to 256 frames per sample
- Uses dedicated Windows APIs (`GetThreadContext`, `RtlLookupFunctionEntry`)
- avoid memory allocation to limit deadlock (i.e. suspended thread might own the malloc lock)

### Sample Collection and Providers

**`ISamplesProvider.h`** - Provider interface
- Abstract interface for sample providers
- Defines `MoveSamples()` for batch sample retrieval
- Implemented by collectors like `CpuTimeProvider`

**`CollectorBase.h`** - Base collector implementation
- Thread-safe sample storage with mutex protection
- Implements `ISamplesProvider` interface
- Provides `Add()` method for collectors to store samples
- Handles sample type values offset management

**`CpuTimeProvider.cpp/.h`** - CPU sampling collector
- Inherits from `CollectorBase`
- Defines sample types: "cpu" (nanoseconds) and "cpu-samples" (count)
- Stores samples collected by `StackSamplerLoop`

**`WallTimeProvider.cpp/.h`** - Walltime sampling collector
- Inherits from `CollectorBase`
- Defines sample types: "wall-time" (nanoseconds)
- Stores samples collected by `StackSamplerLoop`

**`SampleValueTypeProvider.cpp/.h`** - Sample type registry
- Manages registration and deduplication of sample types values
- Provides offset mapping for different sample types values
- Ensures consistent value type definitions across providers

### UI hang detection

`UiHangDetector` monitors one window per profiling session.
Its `DD_UI_Hang` watchdog posts a session-tagged probe; a hook observes when the UI
thread removes it. A probe pending for at least 96 ms starts an episode. Probes from
previous sessions do not acknowledge the current one.

`UiHangProvider` emits `UIHang=true` at detection and `UIHang=false` at recovery.
The first event charges time since the last non-hung check; the second charges
time from detection to acknowledgement. Only these events carry `ui-hang-time`.
Both use the raw stack and RUM view captured at detection. If the start capture
fails, its event is missing; recovery tries a fresh capture under the same ID.

The numeric `hang id` starts at 1 and increases across exports and sessions in
one process. Both events and the hung thread's ordinary CPU/wall samples carry
it; other samples omit it. The same snapshot suppresses ordinary `wait-time` while
the ID is active. Samples before detection aren't labeled; a sample racing a
boundary can fall on either side. An intermediate export can contain only labeled
ordinary samples for that hang. Stopping or exiting during a hang does not
manufacture a recovery event or charge the remaining duration.

For SDK notifications, call `StartProfiler()` → optionally
`RegisterWindowsUIHangCallback()` → `MonitorWindowHangs(hwnd)`. The running session
allows one callback and its caller-owned `user_data` before monitoring succeeds.
Pass `(NULL, NULL)` to clear it, even if none was registered. A failed monitor
attempt leaves registration editable. Once monitoring succeeds, the detector's
callback pair is fixed, even if no callback was registered. Restart starts without
a UI hang callback.

The watchdog delivers STARTED at threshold detection and ENDED on acknowledgment,
in order and with the same numeric ID as matching pprof samples. It attempts raw
stack capture and releases its own suspension before calling the SDK. With a
callback configured, it tries to retain the immutable RUM view at detection
without waiting for the RUM lock or copying strings. Both samples use that view
if available; otherwise both omit view labels rather than reading a later view.
Stack walking and sample publication still run on the watchdog and may delay
notifications. The regular stack sampler runs independently
and may suspend the monitored UI thread or other application threads during the
callback. The callback runs synchronously on the watchdog and must not block,
acquire locks, allocate, or wait or spin for another thread. Every endpoint
sample has a matching callback attempt if one was registered, including during
stop. The watchdog may also notify the SDK when no sample can be captured or
published. Stop keeps the watchdog running until the sampler stops, then signals
and joins it so any endpoint being processed finishes before the SDK can free
`user_data`. Stop does not send a synthetic ENDED event.

### Sample Data Structure

**`Sample.cpp/.h`** - Individual sample representation
- Contains:
  - `_timestamp` - High-precision sample timestamp
  - `_callstack` - Vector of instruction pointer addresses (max 256)
  - `_values` - Metrics values (CPU time, sample count, etc.)
  - `_threadInfo` - Associated thread information
  - `_rumViewContext` - RUM view ID and name captured for the sample
  - `_uiHangSampleKind` - `None`, `Detected` or `Recovered`; only endpoints get `UIHang`
  - `_hangId` - Numeric hang ID at sampling time, or zero to omit the label
- Configurable values array size (default: 16 slots)

### Sample Aggregation and Export

**`SamplesCollector.cpp/.h`** - Sample aggregation coordinator
- Runs two background threads:
  - **"DD_worker"** - Periodically collects samples from providers (60ms interval)
  - **"DD_exporter"** - Periodically exports profiles (60s interval)
- Runs once per profiling session: both threads start or none does, and the
  first `Stop()` joins them and does the final export
- Registers multiple `ISamplesProvider` instances
- Thread-safe sample collection with export mutex
- Forwards samples to `ProfileExporter`

**`ProfileExporter.cpp/.h`** - Profile export manager
- Receives samples from `SamplesCollector`
- Adapts Windows metadata/labels to the pure C aggregation package; delivers owned Zstd bytes
- Refreshes sample label keys after each export: `process_id`, `thread id`, `thread_name`, `rum.view_id`, `trace endpoint`, `UIHang` and `hang id`.
- Generates unique runtime IDs for profile identification

**`PprofAggregator.cpp/.h`** - pure C aggregation adapter
- C++ wrapper around `packages/profile-aggregation`
- Handles profile initialization with sample types
- Supports multiple sample types: CPU_SAMPLES, CPU_TIME_NS, WALL_TIME_NS, etc.
- Provides profile serialization to pprof format
- Manages C profile ownership and reset generations

### Utility and Platform Components

**`OsSpecificApi.cpp/.h`** - Windows-specific system APIs
- Thread User + Kernel CPU time measurement using `GetThreadTimes`
- Thread state detection via `NtQueryInformationThread`
- Processor count detection
- Thread scheduling state determination

**`OpSysTools.cpp/.h`** - OS utility functions
- Thread naming using `SetThreadDescription`/`GetThreadDescription` 
- High-precision timestamp generation
- Dynamic API loading for Windows version compatibility

**`Symbolication.cpp/.h`** - Function name resolution
- Integrates with Windows Debug Help Library (DbgHelp)
- Resolves instruction pointers to function names and line numbers if requested (obfuscated by default - i.e. empty function name)
- Manages symbol handler initialization and cleanup
- Supports module refresh for dynamically loaded libraries


### Data Flow Summary

1. **Initialization**: `dllmain.cpp` creates `Profiler` singleton
2. **Thread Tracking**: New threads automatically registered in `ThreadList`
3. **Sampling**: `StackSamplerLoop` periodically samples CPU-active threads
4. **Stack Capture**: `StackFrameCollector` captures call stacks from these threads
5. **Sample Storage**: `CpuTimeProvider` stores samples via `CollectorBase`
6. **Collection**: `SamplesCollector` worker thread collects samples every 60ms
7. **Aggregation**: `PprofAggregator` aggregates samples through `libdd-c` (`ddc::profiling`)
8. **Export**: `SamplesCollector` exporter thread triggers profile export every 60s
9. **Delivery**: `ProfileExporter` streams Zstd pprof through `libdd-c` and delivers SDK callback bytes or local debug files. Optional standalone HTTP (`DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER=ON`) passes the compressed bytes directly to `libdatadog`'s `ddog_prof_EncodedProfile_from_bytes` + `ddog_prof_Exporter_send_blocking` behind a private export-only boundary. SDK builds set `DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER=OFF` and exclude `libdatadog` completely.

### Threading Model

- **Main Application Threads**: Monitored and sampled
- **DD_StackSampler**: Performs periodic stack sampling (every 10ms)
- **DD_UI_Hang**: Posts probes, records UI hang endpoints, and delivers SDK hang notifications for the monitored window
- **DD_worker**: Collects samples from providers (every 60ms) 
- **DD_exporter**: Exports profiles to backend (every 60s)

### Configuration

Configuration is managed in `Configuration.cpp`. Values come from two sources, with code-based overrides taking precedence:

1. **Environment variables** (`EnvironmentVariables.h`): sampling period (default 20ms), threads to sample (default 5 for walltime, 64 for CPU), upload period (default 60s), service metadata, API key, agent URL, etc.

2. **`SetupProfiler(const ProfilerConfig*)`** (`dd-win-prof.cpp`): Callers pass a `ProfilerConfig` struct; `Configuration::Create()` builds and validates a candidate from its fields. Only a valid candidate replaces the shared `Configuration` instance, so a failed call keeps the previous settings.

**Compatibility**: The lifecycle and SDK-private callback APIs use C linkage. `ProfilingData.struct_size` supports append-only extension, and `DD_WIN_PROF_CALL` makes the callback calling convention explicit. Seven zero-filled reserved bytes make the one-byte `is_last` tail occupy a full 64-bit unit; future fields are appended after that array so they increase `struct_size` instead of consuming implicit tail padding.

**Profile-data callback registration**: `Profiler` stores the function pointer and caller-owned `user_data` registered through `SetupProfilingDataCallback()`. `(NULL, NULL)` unregisters; `(NULL, non-NULL)` is rejected without replacing the previous registration. Registration survives configuration resets and stop/start cycles. Each `ProfileExporter` snapshots both pointers for its run. Stop and unregister before freeing `user_data`.

**Lifecycle serialization**: setup, registration, start, stop and `MonitorWindowHangs()` take the profiler's lifecycle lock, so they wait for one another. Setup and profile-data callback registration fail while the profiler runs; UI hang callback registration is only allowed in a running session before successful monitoring. A shared thread-local guard rejects direct lifecycle and registration calls from either SDK callback before taking the lock: Stop may run the final profile-data callback inline or wait for the exporter or watchdog. Calls from other threads still wait normally.

**Callback delivery and errors**: `ProfilingData.pprof_bytes` is immutable, library-owned, and valid only during the synchronous callback. Retaining consumers copy it before returning. `ProfilingData.result` is zero for a profile; errors have null bytes and size zero. `GetProfilingErrorMessage(uint32_t)` returns static explanatory text, including a fallback for unknown codes. Final export errors have `is_last` set, just like final profiles. An unexpected exception during the final export is reported as `ProfilingErrorCode::InternalError` (5), unless the callback was already invoked for that attempt, so consumers always receive exactly one `is_last` callback per session. Errors do not trigger automatic shutdown.

**Exporter lifecycle and final delivery**: `ProfileExporter::Initialize()` commits its state only after every step succeeds. A failure releases everything it created, so the exporter can be retried or destroyed. `ExportFinal()` makes at most one final attempt and returns a `FinalExportStatus`: delivered; a profile-build, callback, network (transport error or non-2xx response) or internal failure; `LocalWriteFailed` when only the debug pprof file could not be written; or `NotExported` when there is no callback and HTTP export is disabled. `ExportFinal()` is the only final export path; `Export()` is periodic only and returns false when the profile could not be built or delivered (any non-2xx response or transport error), then resets the profile so the next export can recover. Calling `ExportFinal()` again returns `AlreadyFinalized` without sending. The attempt consumes the buffered samples and the RUM records it read, whatever its outcome. A failed final profile is dropped, never retried and never reported as delivered, so a transient network error at stop time loses the final profile; this is intended so that it is sent at most once. After the attempt, the exporter rejects `Add` and `Export`, so nothing reaches a later session, which always gets a new exporter. `Cleanup()` and the noexcept destructor only release resources and never export. The exporter is not thread-safe: `SamplesCollector` serializes every call under its export lock. `StopProfiler()` logs a final status other than `Delivered`.

**No-env-vars mode** (`ProfilerConfig.noEnvVars == true`): The candidate starts from defaults, then only explicit struct fields are applied. All environment variables are ignored. For HTTP delivery, `url` and `apiKey` are mandatory; `SetupProfiler` returns `false` if either is missing. Callback delivery does not require them, but if the callback is unregistered after such a setup, `StartProfiler` fails until a setup provides them.

**ProfilerConfig fields**: `serviceName`, `serviceEnvironment`, `serviceVersion`, `url`, `apiKey`, `tags`, `pprofOutputDirectory`, `symbolizeCallstacks`, plus tuning parameters (`cpuWallTimeSamplingPeriodNs`, `walltimeThreadsThreshold`, etc.). The **log directory** is not configurable via ProfilerConfig; it is set at DLL load time from `DD_TRACE_LOG_DIRECTORY` in `Log.h`.

Function names are not symbolized by default. To enable symbolization, set `ProfilerConfig.symbolizeCallstacks` to `true` before calling `SetupProfiler`.

**Hardcoded settings**:
- Collection period: 60ms  
- Max stack frames: 256

## Next steps 
- lock provider: detect wait pauses (use Wait Chain Transversal Windows API)
- thread lifetime events (start and stop) to identify short lived threads

## Limitations

- Possible issues with thread safety
We will need to ensure no allocations take place in the samples. Could need a `StackSamplerLoopManager` to detect deadlocks

- Thread lists are always ON (even if Profiling is off)
If we do not instrument thread creation, we can not be ready to sample.

- If sample collector is too slow, it can not keep up with samples being added. We should consider adjusting sampling periods if this happens.

- If you Control-C right at the time of thread creation from libdatadog, you will get a PANIC