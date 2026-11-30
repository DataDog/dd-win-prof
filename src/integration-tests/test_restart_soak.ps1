#Requires -Version 7.0

# Restart soak of the UI hang detector through the actual DLL.
#
# Runs UIApp.exe --soak-sessions: many Start -> MonitorWindowHangs -> Stop sessions
# on the same window. Each Stop happens during a detected hang and leaves a probe
# queued for the next session (see SoakProc in UIApp.cpp). Checks:
#   1. UIApp exits cleanly and every Stop finishes within $MaxStopMs
#   2. validate_restart_soak.py: no end sample for the hang active at Stop, the
#      stale probe does not end the next session's hang, and the hang marker does
#      not carry into the next session
#   3. After -WarmupSessions, the thread count, handle count and private memory
#      measured after each Stop show no sustained growth beyond a tolerance
#
# Usage:
#   pwsh src/integration-tests/test_restart_soak.ps1 -Config Release
#   pwsh src/integration-tests/test_restart_soak.ps1 -Sessions 1000 -Config Release
# The 1000-session run takes about 20 minutes.

[CmdletBinding()]
param(
    [ValidateSet("Debug", "Release", "Auto")]
    [string]$Config = "Auto",
    [int]$Sessions = 50,
    [int]$WarmupSessions = 10,
    [string]$OutputRoot = "",
    [switch]$KeepArtifacts
)

$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Definition
$uiAppDir  = Join-Path $scriptDir "..\UIApp"

. (Join-Path $scriptDir "rum_test_helpers.ps1")
. (Join-Path $uiAppDir "find-uiapp.ps1")

# A Stop includes the final export, written to a local file.
$MaxStopMs = 5000
# Growth tolerances. Threads and handles: a few system thread-pool threads and
# their handles appear over time (+3 threads, +6 handles in 1000 sessions).
# Private memory: it swings by about 2.5 MB between sessions as the heap commits
# and releases memory, so only its lowest values are compared. One leaked handle or
# thread per session exceeds them within 40 measured sessions; 1 KB of memory per
# session within 1000.
$ThreadTolerance = 4
$HandleTolerance = 16
$PrivateToleranceBytes = 1MB

Write-Host "`n=== UIApp restart soak ($Sessions sessions) ===" -ForegroundColor Cyan

$pythonCmd = Find-Python
$uiApp = Find-UIApp -ScriptDir $scriptDir -Config $Config

if ($Sessions - $WarmupSessions -lt 4) {
    Write-Error "-Sessions must exceed -WarmupSessions ($WarmupSessions) by at least 4"
    exit 1
}

if (-not $OutputRoot) {
    $OutputRoot = Join-Path $env:TEMP "dd-restart-soak"
}
$runDir = Join-Path $OutputRoot (Get-Date -Format 'yyyyMMdd_HHmmss')
$pprofDir = Join-Path $runDir "pprof"
$logDir = Join-Path $runDir "logs"
$reportPath = Join-Path $runDir "soak.csv"
New-Item -ItemType Directory -Force -Path $pprofDir, $logDir | Out-Null
Write-Host "Run folder: $runDir" -ForegroundColor Gray

$psi = [System.Diagnostics.ProcessStartInfo]::new()
$psi.FileName = $uiApp
$psi.UseShellExecute = $false
$psi.WorkingDirectory = Split-Path -Parent $uiApp
$appArgs = @(
    "--soak-sessions", "$Sessions",
    "--soak-report", $reportPath,
    "--pprofdir", $pprofDir
)
$psi.Arguments = ($appArgs | ForEach-Object { '"' + $_ + '"' }) -join " "

# Same environment as test_ui_hangs.ps1, without CPU profiling.
$psi.EnvironmentVariables["DD_INTERNAL_PROFILING_EXPORT_ENABLED"] = "0"
$psi.EnvironmentVariables["DD_PROFILING_WALLTIME_ENABLED"] = "1"
$psi.EnvironmentVariables["DD_INTERNAL_PROFILING_SAMPLING_RATE"] = "5"
$psi.EnvironmentVariables["DD_INTERNAL_PROFILING_WALLTIME_THREADS_THRESHOLD"] = "64"
$psi.EnvironmentVariables["DD_TRACE_LOG_DIRECTORY"] = $logDir
$psi.EnvironmentVariables["DD_PROFILING_CPU_ENABLED"] = "0"
$psi.EnvironmentVariables["DD_PROFILING_AUTO_START"] = "0"
foreach ($name in @("DD_API_KEY", "DD_TRACE_AGENT_URL", "DD_AGENT_HOST", "DD_TRACE_AGENT_PORT")) {
    $null = $psi.EnvironmentVariables.Remove($name)
}

# About 1.1 s per session, plus Stop and Start.
$processTimeoutMs = $Sessions * 3000 + 60000
$proc = [System.Diagnostics.Process]::Start($psi)
if (-not $proc.WaitForExit($processTimeoutMs)) {
    try { $proc.Kill() } catch {}
    Assert $false "UIApp exited within ${processTimeoutMs}ms (timed out)"
}
else {
    Assert ($proc.ExitCode -eq 0) "UIApp exited with code 0 (got $($proc.ExitCode))"
}

$rows = @()
if (Test-Path $reportPath) {
    $rows = @(Import-Csv $reportPath)
}
Assert ($rows.Count -eq $Sessions) "Report has one row per session ($($rows.Count) of $Sessions)"

# -- Stop duration -------------------------------------------------------------
$slowStops = @($rows | Where-Object { [long]$_.stop_ms -gt $MaxStopMs })
$maxStop = ($rows | Measure-Object -Property stop_ms -Maximum).Maximum
Assert ($slowStops.Count -eq 0) ("Every Stop during an active hang took at most ${MaxStopMs}ms (max ${maxStop}ms" +
    $(if ($slowStops.Count -gt 0) { ", first slow: session $($slowStops[0].session)" } else { "" }) + ")")

# -- Per-session profiles --------------------------------------------------------
$validatorArgs = @((Join-Path $scriptDir "validate_restart_soak.py"), "--pprof-dir", $pprofDir, "--report", $reportPath)
if ($pythonCmd -eq "py -3") {
    $output = & py -3 @validatorArgs 2>&1
} else {
    $output = & $pythonCmd @validatorArgs 2>&1
}
$validatorExit = $LASTEXITCODE
$output | ForEach-Object { Write-Host "    $_" }
Assert ($validatorExit -eq 0) "validate_restart_soak.py passed (exit $validatorExit)"

# -- Resource growth after warm-up ---------------------------------------------
# Sustained growth: the lowest value of the last quarter of the measured sessions
# exceeds the lowest value of the first quarter by more than the tolerance. Lowest
# values ignore transient peaks; a failure names the first session over the limit.
$measured = @($rows | Where-Object { [int]$_.session -gt $WarmupSessions })
if ($measured.Count -ge 4) {
    $quarter = [math]::Floor($measured.Count / 4)
    $categories = @(
        @{ Name = "threads";       Column = "threads";       Tolerance = $ThreadTolerance },
        @{ Name = "handles";       Column = "handles";       Tolerance = $HandleTolerance },
        @{ Name = "private bytes"; Column = "private_bytes"; Tolerance = $PrivateToleranceBytes }
    )
    foreach ($category in $categories) {
        $column = $category.Column
        $values = [long[]]@($measured | ForEach-Object { [long]$_.$column })
        $first = ($values[0..($quarter - 1)] | Measure-Object -Minimum).Minimum
        $last = ($values[($values.Count - $quarter)..($values.Count - 1)] | Measure-Object -Minimum).Minimum
        $limit = $first + $category.Tolerance
        $perSession = [math]::Round(($last - $first) / ($values.Count - $quarter))
        $max = ($values | Measure-Object -Maximum).Maximum
        $detail = "first-quarter min $first, last-quarter min $last, max $max, " +
            "$perSession per session, tolerance $($category.Tolerance)"
        if ($last -gt $limit) {
            $over = $measured | Where-Object { [long]$_.$column -gt $limit } | Select-Object -First 1
            Assert $false "$($category.Name) grew from session $($over.session): $($over.$column) > $limit ($detail)"
        } else {
            Assert $true "$($category.Name) stable after warm-up ($detail)"
        }
    }
} else {
    Assert $false "At least 4 sessions measured after warm-up ($($measured.Count))"
}

# -- Summary & cleanup -----------------------------------------------------------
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
