# Integration Tests

End-to-end integration tests that run the **Runner** executable and validate the profiler's output (log files and pprof content).

Unlike the unit tests in `src/Tests/` (C++ / Google Test), these tests exercise the full profiling pipeline: profiler setup, sample collection, export, and file output. A Python helper decompresses current Zstd pprof files and historical LZ4 files. New debug files use the `.zstd.pprof` suffix. Historical files may use `.lz4.pprof`; detect compression from the bytes, not the filename.

## Prerequisites

- **Runner.exe** built (Debug or Release) -- see [`src/Runner/README.md`](../Runner/README.md)
- **UIApp.exe** built (only for the UI-hang test) -- `cmake --build build --config Debug --target UIApp`
- **Python 3.9+** with pip, accessible via `python` or `py -3` (Windows launcher)

### Python dependencies

| Package | Purpose |
|---------|---------|
| `lz4` | Decompress historical LZ4 pprof files |
| `zstandard` | Decompress current Zstd pprof files |
| `protobuf` | Parse the Google pprof protobuf format |
| `grpcio-tools` | Compile `profile.proto` into Python bindings on first run |

Install all at once:

```powershell
.\install-dependencies.ps1
```

Or manually:

```powershell
pip install -r requirements.txt
```

## Running the tests

### Local test (no API key required)

Validates local output only: pprof files, RUM labels, view/session JSON records.
Disables HTTP export while retaining local capture, so no network access or API key is needed. **This is what CI runs.**

```powershell
.\test_rum_scenario.ps1
.\test_rum_scenario.ps1 -Config Release
.\test_rum_scenario.ps1 -Iterations 3
```

| Parameter | Default | Description |
|-----------|---------|-------------|
| `-Config` | `Auto` | Build config: `Debug`, `Release`, or `Auto` (tries Debug first) |
| `-Iterations` | `3` | Number of Runner iterations (more iterations = more samples) |
| `-RunnerPath` | empty | Explicit executable path for a non-default build directory |

### UI-hang test (no API key required)

Exercises the UI hang detector via **UIApp** in headless automation mode. For
each hang kind (Sleep, Wait, CPU) it launches `UIApp.exe`, waits for it to
finish, and validates the pprof with `validate_ui_hangs.py`: `UIHang=true/false`
pairs exist on `UIApp_Main` with the expected reason stack and durations, and no
ordinary wait sample overlaps a detected hang. Hang endpoints carry only
`ui-hang-time` / `nanoseconds`, with zero CPU/wall/wait values; ordinary samples
carry zero hang duration. Detection and recovery contribute disjoint durations,
not two copies of the full freeze. Ordinary wall sampling continues during hangs,
and CPU sampling remains enabled for the CPU case. A dedicated lifecycle case also
runs two start/monitor/stop sessions in the same process and verifies that stop
without start, monitor outside a running session, and repeated start are
rejected. Each session uses a distinct synthetic RUM view, and the validator
requires one complete hang pair under each view. **This is what CI runs.**

```powershell
pwsh .\test_ui_hangs.ps1 -Config Debug -KeepArtifacts
pwsh .\test_ui_hangs.ps1 -Config Release -KeepArtifacts
```

| Parameter | Default | Description |
|-----------|---------|-------------|
| `-Config` | `Auto` | Build config: `Debug`, `Release`, or `Auto` |
| `-UIAppPath` | empty | Explicit UIApp executable for a non-default build directory; invalid paths fail without fallback |
| `-HangDurationMs` | `1500` | Freeze duration per hang |
| `-Cycles` | `2` | Number of hangs per kind |
| `-OutputRoot` | `%TEMP%\dd-ui-hang-test` | Parent folder; each run creates a `yyyyMMdd_HHmmss` subfolder holding per-kind `pprof`/`logs` |
| `-KeepArtifacts` | *(off)* | Keep artifacts even on success (kept automatically on failure) |

`validation.json` retains decoded samples and per-pair duration, wait-isolation,
CPU and wall coverage evidence when artifacts are kept. Windows PowerShell 5.1
and PowerShell 7 are supported; select the configuration explicitly to avoid
using an older Debug executable.

For a quick visual smoke run without validation:

```powershell
build/src/UIApp/Debug/UIApp.exe --auto-hang all --hang-duration-ms 1500 `
  --hang-cycles 1 --pprofdir "$env:TEMP/ui-hangs" --symbolize
```

### UI restart soak (no API key required)

Runs `UIApp.exe --soak-sessions`: many Start -> MonitorWindowHangs -> Stop
sessions on the same window. Each Stop happens during a detected hang, and the
next session starts while the UI thread is still blocked, with the previous
session's probe still queued. `validate_restart_soak.py` checks that the hang
active at Stop gets no end sample, that the stale probe does not end the next
session's hang, and that the next session emits wait samples before its first
hang (no hang marker carried over). A session whose hang active at Stop got no
start sample is tolerated and counted in the output
([PROF-16968](https://datadoghq.atlassian.net/browse/PROF-16968)).

The thread count, handle count and private memory measured after each Stop must
show no sustained growth over the second half of the sessions (the last 40 after
warm-up in short runs). The lowest value of the window's second half may exceed
the lowest value of its first half by at most 4 threads, 16 handles and 1 MB. On
windows of at least 200 sessions, the slope of the lowest values of 8 blocks must
also stay under 0.02 threads, 0.02 handles and 512 bytes per session: the
`GetNativeThreadName` leak (3 x 146 bytes per session) gave 759 bytes per session,
fixed runs 149 to 361. A failure names the session or the window and the category.
CI runs 50 sessions in Release (about 1 minute).

```powershell
pwsh .\test_restart_soak.ps1 -Config Release
pwsh .\test_restart_soak.ps1 -Sessions 1000 -Config Release   # about 20 minutes
```

| Parameter | Default | Description |
|-----------|---------|-------------|
| `-Config` | `Auto` | Build config: `Debug`, `Release`, or `Auto` |
| `-Sessions` | `50` | Number of sessions |
| `-WarmupSessions` | `10` | Sessions excluded from the growth check (one-time initialization) |
| `-OutputRoot` | `%TEMP%\dd-restart-soak` | Parent folder; each run creates a `yyyyMMdd_HHmmss` subfolder with `soak.csv`, per-session `pprof` folders and `logs` |
| `-KeepArtifacts` | *(off)* | Keep artifacts even on success (kept automatically on failure) |

`soak.csv` has one row per session: Stop duration, threads, handles and private
bytes after Stop, and the times used by the stale-probe and end-sample checks.

### Send test (API key required)

Standalone HTTP is rejected until libdatadog exposes a supported compressed-byte request API. The legacy commands below do not work on this branch. They remain as the baseline test recipe; callback delivery is tested separately. Do not supply credentials to work around this limitation.

```powershell
.\test_rum_scenario_send.ps1 -Url http://localhost:8126 -ApiKey <your-key>
.\test_rum_scenario_send.ps1 -Url http://localhost:8126 -ApiKey <your-key> -Config Release
```

| Parameter | Default | Description |
|-----------|---------|-------------|
| `-Url` | *(required)* | Datadog agent or intake URL |
| `-ApiKey` | *(required)* | Datadog API key |
| `-Config` | `Auto` | Build config: `Debug`, `Release`, or `Auto` |
| `-Iterations` | `3` | Number of Runner iterations |

## Test inventory

| Script | Scenario | What it validates |
|--------|----------|-------------------|
| `test_rum_scenario.ps1` | Runner scenario 5 (local) | Log messages; pprof samples carry expected `rum.view_id` / `trace endpoint` labels; samples without RUM labels exist during "no active view" gaps; `.rum-views.json` files contain view and session records with valid timestamps and durations |
| `test_rum_scenario_send.ps1` | Runner scenario 5 (with send) | Everything above **plus** successful profile upload to the backend (HTTP 200, no send errors) |
| `test_ui_hangs.ps1` | UIApp Sleep / Wait / CPU hangs and profiler restart (local) | Per kind: UIApp exits cleanly, final export logged, and `UIHang=true/false` pairs on `UIApp_Main` have the expected reason stack, `ui-hang-time > 0`, zero CPU/wall/wait values, ordered timestamps, no ordinary wait overlapping a detected hang, and (CPU) positive `cpu-time` during the hang. The lifecycle case verifies invalid API calls and one hang pair in each of two session-specific RUM views. |
| `test_restart_soak.ps1` | UIApp repeated sessions on one window (local) | Stop during an active hang is bounded and emits no end sample, a stale probe does not end the next session's hang, no hang marker carries over, and no sustained thread, handle or private memory growth after warm-up |

## Regular regression tests

The provider vector, phase-context, callback/reset and HTTP tests in
`UiHangProfileTests.cpp` run in the ordinary C++ suite. The real UIApp validator
above checks the emitted five-column schema, values and per-phase isolation.
Synthetic partial-flush tests do not simulate detector capture failure, an
unresolved hang or the recovery-race clamp.

`Tests.exe` (or `ctest --test-dir build/src/Tests -C Release --output-on-failure`) runs
aggregator custom-type/reset/period, callback ownership/Zstd, and loopback HTTP
policy/thread-transition tests without credentials, opt-in variables or a Python
launcher. HTTP traffic stays on an ephemeral loopback port.

Python discovery also decodes the ordinary native tests' output to check exact
custom names/units, period and post-reset values, plus hang callback/HTTP values
and partial-flush isolation. On Windows, build Release `Tests.exe` first;
`DD_WIN_PROF_TESTS_EXE` can select another built configuration. These native wire
checks run automatically in the existing Release integration CI step; non-Windows
discovery skips only the native executable cases:

```powershell
python -m unittest discover -s src/integration-tests -p "test_*.py" -v
```

Historical v19/v47 A/B results are archived locally. They are not a committed
migration harness or a release-validation framework.

## Utilities

### `pprof_utils.py`

Python helper for reading historical LZ4 and current Zstd pprof files.

```
python pprof_utils.py labels <file.zstd.pprof>
```

Outputs a JSON array of samples with their resolved string labels:

```json
[
  { "labels": { "rum.view_id": "111...", "trace endpoint": "HomePage", "thread name": "..." } },
  { "labels": { "thread name": "..." } }
]
```

On first run it auto-generates `profile_pb2.py` from `profile.proto` using `grpcio-tools`.

## File layout

```
src/integration-tests/
  rum_test_helpers.ps1         # Shared helpers (Assert, Find-Python, Show-TestSummary)
  install-dependencies.ps1     # One-step Python dependency installer
  requirements.txt             # Python packages: lz4, zstandard, protobuf, grpcio-tools
  profile.proto                # Google pprof protobuf definition
  pprof_utils.py               # LZ4/Zstd decompress + protobuf parse + JSON output
  validate_ui_hangs.py         # UI-hang pprof validator (values, labels, stacks, timing)
  validate_restart_soak.py     # Per-session checks of the restart soak profiles
  test_rum_scenario.ps1        # RUM scenario 5 integration test (local, no API key)
  test_rum_scenario_send.ps1   # RUM scenario 5 integration test (with backend send)
  test_ui_hangs.ps1            # UIApp UI-hang integration test (local, no API key)
  test_restart_soak.ps1        # UIApp restart soak (local, no API key)
  README.md                    # This file
```

UIApp discovery lives next to the app: [`src/UIApp/find-uiapp.ps1`](../UIApp/find-uiapp.ps1).
