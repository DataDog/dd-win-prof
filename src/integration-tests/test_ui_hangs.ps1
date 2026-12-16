#Requires -Version 5.1

# Integration test for UIApp UI-hang detection (Sleep / Wait / CPU).
# Does NOT require an API key or network access -- validates local pprof output only.
#
# For each hang kind, plus one two-session profiler lifecycle case, it launches
# UIApp.exe in headless automation mode, waits for it to exit, then validates
# the produced pprof with validate_ui_hangs.py:
#   1. UIApp exits cleanly (exit code 0)
#   2. Profiler log contains the final export message
#   3. At least one .pprof file was written
#   4. UIHang=true/false pairs exist with the expected reason stack and
#      ui-hang-time durations, zero CPU/wall/wait values on hang records,
#      and labeled ordinary wall/wait (sleep/wait) or CPU (cpu) coverage
#   5. Invalid start/monitor/stop combinations are rejected with warnings
#   6. Each lifecycle run exports its own completed RUM session record
# If UIApp does not exit in time, a full dump and, when cdb is installed, the
# stacks of all its threads are saved in the case folder before it is killed.
#
# Prerequisites:
#   - UIApp.exe built (Debug or Release):
#       cmake --build build --config Debug --target UIApp
#   - Python 3 with lz4, zstandard, protobuf, grpcio-tools installed:
#       pip install -r src/integration-tests/requirements.txt
#
# Usage (local):
#   pwsh src/integration-tests/test_ui_hangs.ps1 -Config Debug -KeepArtifacts
#   pwsh src/integration-tests/test_ui_hangs.ps1 -Config Release
#
# Tip: for a quick visual smoke run of the automation without validation:
#   build/src/UIApp/Debug/UIApp.exe --auto-hang all --hang-duration-ms 1500 `
#     --hang-cycles 1 --pprofdir "$env:TEMP/ui-hangs" --symbolize

[CmdletBinding()]
param(
    [ValidateSet("Debug", "Release", "Auto")]
    [string]$Config = "Auto",
    [string]$UIAppPath = "",
    [int]$HangDurationMs = 1500,
    [int]$Cycles = 2,
    [string]$OutputRoot = "",
    [switch]$KeepArtifacts
)

$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Definition
$uiAppDir  = Join-Path $scriptDir "..\UIApp"

. (Join-Path $scriptDir "rum_test_helpers.ps1")
. (Join-Path $uiAppDir "find-uiapp.ps1")

# Wall-time sampling period (ms). Passed to the profiler and reused as the
# validator's boundary slack unit.
$SamplingMs = 5
$WalltimeThreadsThreshold = 64

Write-Host "`n=== UIApp UI-Hang Integration Test (local) ===" -ForegroundColor Cyan
Write-Host ""

$pythonCmd = Find-Python
if ($UIAppPath) {
    if (-not (Test-Path -LiteralPath $UIAppPath -PathType Leaf) -or
        [System.IO.Path]::GetExtension($UIAppPath) -ine '.exe') {
        throw "UIAppPath must name an existing executable file: $UIAppPath"
    }
    $uiApp = (Resolve-Path -LiteralPath $UIAppPath).Path
    Write-Host "Using explicit UIApp.exe: $uiApp" -ForegroundColor Green
} else {
    $uiApp = Find-UIApp -ScriptDir $scriptDir -Config $Config
}

# OutputRoot is the parent folder; each run gets its own date_time subfolder so
# repeated runs never clobber one another.
if (-not $OutputRoot) {
    $OutputRoot = Join-Path $env:TEMP "dd-ui-hang-test"
}
$runDir = Join-Path $OutputRoot (Get-Date -Format 'yyyyMMdd_HHmmss')
New-Item -ItemType Directory -Force -Path $runDir | Out-Null
Write-Host "Output root : $OutputRoot" -ForegroundColor Gray
Write-Host "Run folder  : $runDir" -ForegroundColor Gray
Write-Host ""

# Runs validate_ui_hangs.py, transparently handling the "py -3" launcher form.
function Invoke-Validator(
    [string]$pprofDir,
    [string]$kind,
    [int]$expectedCycles,
    [int]$durationMs,
    [bool]$requireMiddle,
    [bool]$lifecycle
) {
    $scriptPath = Join-Path $scriptDir "validate_ui_hangs.py"
    $validatorArgs = @(
        $scriptPath,
        "--pprof-dir", $pprofDir,
        "--report-json", (Join-Path (Split-Path -Parent $pprofDir) "validation.json"),
        "--kind", $kind,
        "--cycles", "$expectedCycles",
        "--duration-ms", "$durationMs",
        "--sampling-ms", "$SamplingMs",
        "--walltime-threads-threshold", "$WalltimeThreadsThreshold"
    )
    if ($requireMiddle) { $validatorArgs += "--require-middle" }
    if ($lifecycle) { $validatorArgs += "--lifecycle" }
    $output = & {
        $ErrorActionPreference = 'Continue'
        $global:LASTEXITCODE = 1
        if ($pythonCmd -eq "py -3") {
            & py -3 @validatorArgs 2>&1
        } else {
            & $pythonCmd @validatorArgs 2>&1
        }
    }
    $code = $LASTEXITCODE
    $output | ForEach-Object { Write-Host "    $_" }
    return $code
}

# Before a timed-out UIApp is killed: writes a full dump to <caseRoot>\UIApp.dmp
# and, when cdb is installed, prints every thread's stack (also saved to
# <caseRoot>\stacks.txt) so the hang can be diagnosed from the CI log alone.
function Save-HungProcessDiagnostics(
    [System.Diagnostics.Process]$proc,
    [string]$caseRoot
) {
    if (-not ("UiHangTest.DumpWriter" -as [type])) {
        Add-Type -Namespace UiHangTest -Name DumpWriter -MemberDefinition @'
[DllImport("dbghelp.dll", SetLastError = true)]
public static extern bool MiniDumpWriteDump(
    IntPtr hProcess, uint processId, Microsoft.Win32.SafeHandles.SafeFileHandle hFile,
    uint dumpType, IntPtr exceptionParam, IntPtr userStreamParam, IntPtr callbackParam);
'@
    }

    $dumpPath = Join-Path $caseRoot "UIApp.dmp"
    # MiniDumpWithFullMemory | MiniDumpWithHandleData | MiniDumpWithUnloadedModules
    # | MiniDumpWithThreadInfo
    $dumpType = 0x2 -bor 0x4 -bor 0x20 -bor 0x1000
    $file = [System.IO.File]::Create($dumpPath)
    try {
        $written = [UiHangTest.DumpWriter]::MiniDumpWriteDump(
            $proc.Handle, [uint32]$proc.Id, $file.SafeFileHandle, $dumpType,
            [IntPtr]::Zero, [IntPtr]::Zero, [IntPtr]::Zero
        )
        $dumpError = [System.Runtime.InteropServices.Marshal]::GetLastWin32Error()
    } finally {
        $file.Dispose()
    }
    if ($written) {
        Write-Host "    Dump written: $dumpPath" -ForegroundColor Yellow
    } else {
        Write-Host "    WARN: MiniDumpWriteDump failed (error $dumpError)" -ForegroundColor Yellow
    }

    $cdb = Join-Path ${env:ProgramFiles(x86)} "Windows Kits\10\Debuggers\x64\cdb.exe"
    if (-not (Test-Path $cdb)) {
        Write-Host "    cdb not found; no stacks printed" -ForegroundColor Yellow
        return
    }
    $stacksPath = Join-Path $caseRoot "stacks.txt"
    $symbolPath = "$(Split-Path -Parent $uiApp);srv*$env:TEMP\symbols*https://msdl.microsoft.com/download/symbols"
    # Non-invasive attach: the process is left as is and killed afterwards.
    $cdbProc = Start-Process -FilePath $cdb -NoNewWindow -PassThru `
        -RedirectStandardOutput $stacksPath `
        -ArgumentList @("-pv", "-p", "$($proc.Id)", "-y", "`"$symbolPath`"", "-c", "`"~* kn 50; qd`"")
    if (-not $cdbProc.WaitForExit(180000)) {
        try { $cdbProc.Kill() } catch {}
        Write-Host "    WARN: cdb did not finish within 180s" -ForegroundColor Yellow
    }
    if (Test-Path $stacksPath) {
        Write-Host "    Thread stacks of the hung UIApp:" -ForegroundColor Yellow
        Get-Content $stacksPath | ForEach-Object { Write-Host "      $_" }
    }
}

$cases = @(
    [pscustomobject]@{ Name = "sleep";     Kind = "sleep"; Cycles = $Cycles; Sessions = 1; Lifecycle = $false },
    [pscustomobject]@{ Name = "wait";      Kind = "wait";  Cycles = $Cycles; Sessions = 1; Lifecycle = $false },
    [pscustomobject]@{ Name = "cpu";       Kind = "cpu";   Cycles = $Cycles; Sessions = 1; Lifecycle = $false },
    [pscustomobject]@{ Name = "multi-profile"; Kind = "sleep"; Cycles = 1; Sessions = 1; Lifecycle = $false; DurationMs = 3500; UploadPeriod = 1 },
    [pscustomobject]@{
        Name = "lifecycle"
        Kind = "sleep"
        Cycles = 1
        Sessions = 2
        Lifecycle = $true
    }
)

foreach ($case in $cases) {
    $caseName = $case.Name
    $kind = $case.Kind
    $caseCycles = $case.Cycles
    $sessions = $case.Sessions
    $expectedCycles = $caseCycles * $sessions
    $durationMs = if ($case.DurationMs) { $case.DurationMs } else { $HangDurationMs }

    Write-Host "=== UIApp hang: $caseName ===" -ForegroundColor Cyan

    $caseRoot = Join-Path $runDir $caseName
    $pprofDir = Join-Path $caseRoot "pprof"
    $logDir   = Join-Path $caseRoot "logs"
    New-Item -ItemType Directory -Force -Path $pprofDir, $logDir | Out-Null

    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $uiApp
    $psi.UseShellExecute = $false
    $psi.WindowStyle = [System.Diagnostics.ProcessWindowStyle]::Hidden
    $psi.WorkingDirectory = Split-Path -Parent $uiApp

    $appArgs = @(
        "--auto-hang", $kind,
        "--hang-duration-ms", "$durationMs",
        "--hang-cycles", "$caseCycles",
        "--pprofdir", $pprofDir,
        "--symbolize"
    )
    if ($case.Lifecycle) {
        $appArgs += "--test-profiler-lifecycle"
    }
    # Arguments are fixed switches, integers, or paths with no trailing backslash.
    $psi.Arguments = ($appArgs | ForEach-Object { '"' + $_ + '"' }) -join " "

    # No backend upload; local debug pprof only. Small sampling period so short
    # hangs still yield samples. CPU profiling only for the CPU kind, so that
    # CPU sampling does not independently reset wait state for Sleep/Wait and
    # make the no-overlap check flaky.
    $psi.EnvironmentVariables["DD_INTERNAL_PROFILING_EXPORT_ENABLED"] = "0"
    $psi.EnvironmentVariables["DD_PROFILING_WALLTIME_ENABLED"] = "1"
    $psi.EnvironmentVariables["DD_INTERNAL_PROFILING_SAMPLING_RATE"] = "$SamplingMs"
    $psi.EnvironmentVariables["DD_INTERNAL_PROFILING_WALLTIME_THREADS_THRESHOLD"] = "$WalltimeThreadsThreshold"
    $psi.EnvironmentVariables["DD_TRACE_LOG_DIRECTORY"] = $logDir
    if ($case.UploadPeriod) {
        $psi.EnvironmentVariables["DD_PROFILING_UPLOAD_PERIOD"] = "$($case.UploadPeriod)"
    }
    $psi.EnvironmentVariables["DD_PROFILING_CPU_ENABLED"] = if ($kind -eq "cpu") { "1" } else { "0" }
    foreach ($name in @(
        "DD_API_KEY",
        "DD_TRACE_AGENT_URL",
        "DD_AGENT_HOST",
        "DD_TRACE_AGENT_PORT"
    )) {
        $null = $psi.EnvironmentVariables.Remove($name)
    }

    # Generous per-process budget: each session runs its requested hangs plus
    # warmup/recovery time, followed by profiler shutdown/export.
    $processTimeoutMs =
        ($sessions * (($caseCycles * ($durationMs + 1000)) + 1000)) + 30000
    if ($case.Lifecycle) {
        # Only Stop should export in this case, even if the parent exports every second.
        $psi.EnvironmentVariables["DD_PROFILING_UPLOAD_PERIOD"] = [string]([Math]::Ceiling($processTimeoutMs / 1000) + 1)
    }
    $proc = [System.Diagnostics.Process]::Start($psi)
    $exited = $proc.WaitForExit($processTimeoutMs)
    if (-not $exited) {
        try { Save-HungProcessDiagnostics $proc $caseRoot } catch {
            Write-Host "    WARN: could not capture hang diagnostics: $_" -ForegroundColor Yellow
        }
        try { $proc.Kill() } catch {}
        Assert $false "[$caseName] UIApp exited within ${processTimeoutMs}ms (timed out)"
        continue
    }
    $exitCode = $proc.ExitCode

    Assert ($exitCode -eq 0) "[$caseName] UIApp exited with code 0 (got $exitCode)"

    # -- Validate profiler log --------------------------------------------------
    $logFiles = Get-ChildItem -Path $logDir -Filter "DD-InprocProfiler-*.log" -ErrorAction SilentlyContinue
    Assert ($logFiles.Count -gt 0) "[$caseName] Profiler log file exists ($($logFiles.Count) found)"
    if ($logFiles.Count -gt 0) {
        $logContent = Get-Content $logFiles[0].FullName -Raw
        $lastExportCount = [regex]::Matches($logContent, "C profile #[0-9]+ final, compressed bytes:").Count
        Assert ($lastExportCount -ge $sessions) "[$caseName] Final export ran for all $sessions session(s)"

        if ($case.Lifecycle) {
            $notRunningCount = [regex]::Matches($logContent, "Profiler is not running\.").Count
            $monitorWithoutStartCount = [regex]::Matches(
                $logContent,
                "Profiler must be started before monitoring window hangs\."
            ).Count
            $alreadyRunningCount = [regex]::Matches(
                $logContent,
                "Profiler is already running\."
            ).Count

            Assert ($notRunningCount -ge 1) "[$caseName] Stop without start emitted a warning"
            Assert ($monitorWithoutStartCount -ge 2) "[$caseName] Monitor without start and after stop were rejected"
            Assert ($alreadyRunningCount -ge 2) "[$caseName] Repeated start was rejected in both sessions"
        }
    }

    # -- Validate pprof content -------------------------------------------------
    $pprofFiles = Get-ChildItem -Path $pprofDir -Filter "*.pprof" -ErrorAction SilentlyContinue
    Assert ($pprofFiles.Count -ge $sessions) "[$caseName] Each session wrote a .pprof file ($($pprofFiles.Count) found)"

    if ($pprofFiles.Count -gt 0) {
        $validatorExit = Invoke-Validator $pprofDir $kind $expectedCycles $durationMs ([bool]$case.UploadPeriod) $case.Lifecycle
        Assert ($validatorExit -eq 0) "[$caseName] validate_ui_hangs.py passed (exit $validatorExit)"
    }
    if ($case.Lifecycle) {
        $profiles = @($pprofFiles | Sort-Object Name)
        Assert ($profiles.Count -eq 2) "[$caseName] One profile per lifecycle run"
        $companions = @(Get-ChildItem -Path $pprofDir -Filter "*.rum-views.json")
        Assert ($companions.Count -eq 2) "[$caseName] Both runs wrote session metadata"
        $expectedSessionIds = @("00000000-0000-4000-8000-000000000002", "00000000-0000-4000-8000-000000000003")
        for ($i = 0; $i -lt [Math]::Min($profiles.Count, $expectedSessionIds.Count); ++$i) {
            $companion = $profiles[$i].FullName -replace '\.zstd\.pprof$', '.rum-views.json'
            $metadata = Get-Content -LiteralPath $companion -Raw | ConvertFrom-Json
            Assert ($metadata.views -is [array] -and $metadata.sessions -is [array]) "[$caseName] Run $($i + 1) has both metadata arrays"
            Assert ($metadata.views.Count -eq 0 -and $metadata.sessions.Count -eq 1 `
                -and $metadata.sessions[0].sessionId -eq $expectedSessionIds[$i] `
                -and $metadata.sessions[0].startClocks.timeStamp -gt 0 `
                -and $metadata.sessions[0].duration -gt 0) "[$caseName] Run $($i + 1) wrote only its completed RUM session"
        }
    }
}

# -- Summary & cleanup --------------------------------------------------------

$failCount = Show-TestSummary

if ($KeepArtifacts -or $failCount -gt 0) {
    Write-Host ""
    Write-Host "Artifacts kept at: $runDir" -ForegroundColor Cyan
} else {
    try {
        Remove-Item -Recurse -Force $runDir -ErrorAction SilentlyContinue
    } catch {
        Write-Host "  WARN: Could not clean up $runDir" -ForegroundColor Yellow
    }
}

exit $failCount
