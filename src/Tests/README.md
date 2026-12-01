# Tests

Unit tests for dd-win-prof, built with [Google Test](https://github.com/google/googletest).

## Prerequisites

[Configure CMake](../../CONTRIBUTING.md#development-setup) with
`DD_WIN_PROF_BUILD_TESTS=ON` (the top-level default). GoogleTest is fetched by CMake;
NuGet is not used.

## Building and Running

From the repository root:

```powershell
cmake --build build --target Tests --config Debug
.\build\src\Tests\Debug\Tests.exe
```

Replace `Debug` with `Release` for a Release run. CMake copies its required
`datadog_profiling_ffi.dll` beside `Tests.exe`.

## Test Files

| File | Description |
|------|-------------|
| `ConfigurationTests.cpp` | Defaults, environment handling, `Configuration::Create` validation, `ResetToDefaults`, `noEnvVars` mode, and zero-init defaults |
| `ProfilingDataCallbackTests.cpp` | C callback registration, caller-owned context and borrowed bytes, atomic setup commit, lifecycle serialization and callback reentrancy rejection, error recovery, and final delivery |
| `ProfileExporterTests.cpp` | `ProfileExporter` initialization (including failure, rollback and retry), tag preparation, defaults-only and API-overridden configs, HTTP delivery, exactly-once final export and its statuses, `SamplesCollector::Stop` final status |
| `PprofAggregatorTests.cpp` | libdatadog pprof aggregation, custom sample types, reset behavior, periods, and profile serialization |
| `CpuOverlapTests.cpp` | CPU interval overlap calculations and sub-millisecond precision |
| `UiHangProfileTests.cpp` | UI-hang duration values, phase context, callback/HTTP serialization, and isolation across flushes |
| `ProfilerShutdownTests.cpp` | Process termination skips cleanup even when the profiler lock is held |
| `ProfilingSessionTests.cpp` | Per-run ownership, startup rollback, reverse-order teardown, final export, and isolation across sessions |
| `ProfilingErrorMessageTests.cpp` | Static error descriptions and unknown-code fallback |
| `ThreadListTests.cpp` | Thread registration, iteration, removal, and sampling-state reset |
| `SymbolicationTests.cpp` | Call stack symbolization and function name resolution |
| `DynamicModuleTests.cpp` | Dynamically loaded module handling |
| `UuidTests.cpp` | UUID generation and formatting |
| `SamplesCollectorTests.cpp` | `SamplesCollector` rollback when either worker cannot be created, workers detached under a simulated loader lock, final export once (also with concurrent `Stop`), repeated `Stop`, per-instance shutdown state, and destruction |
| `StackSamplerLoopTests.cpp` | `StackSamplerLoop` one-shot runs, fresh loop per session, immediate wake-up on `Stop`, repeated `Stop`, no sample after a stop request, and destruction |
| `RumContextTests.cpp` | RUM context structs, `Profiler` RUM state management, `Sample` view context, `ProfileExporter` RUM tags/labels |
| `UiHangDetectorLifetimeTests.cpp` | `UiHangDetector` activation rollback and retry for each stage, active-instance lifetime, teardown order, and hook callback or probe post racing `Stop`/destruction, driven through a fake runtime |
| `UiHangDetectorSessionTests.cpp` | Session-tagged probes, stale-probe rejection after restart, hang recovery, and active-hang cleanup at stop |

## Integration Tests

For end-to-end tests that run the Runner executable and validate pprof file content, see [`src/integration-tests/README.md`](../integration-tests/README.md).
