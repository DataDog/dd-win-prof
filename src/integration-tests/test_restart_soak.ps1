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
#   3. Over the second half of the sessions, the thread count, handle count and
#      private memory measured after each Stop show no sustained growth: lowest
#      values within a tolerance, and on long runs a per-session slope limit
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
# their handles appear over time (+3 to +5 threads in 1000 sessions, as steps).
# Private memory: it swings by about 2.5 MB between sessions as the heap commits
# and releases memory, so only its lowest values are compared. One leaked handle or
# thread per session exceeds them within 40 sessions.
$ThreadTolerance = 4
$HandleTolerance = 16
$PrivateToleranceBytes = 1MB
# Slope limits per session. On 1000-session runs (window 501-1000), the
# GetNativeThreadName leak (3 x 146 bytes per session) gave 759 bytes per session
# and fixed runs 149 to 361; threads and handles 0.0013 (one thread-pool step).
# 0.02 fails one leaked thread or handle per 50 sessions.
$ThreadSlopeLimit = 0.02
$HandleSlopeLimit = 0.02
$PrivateSlopeLimitBytes = 512
$MinWindowSessions = 40
$SlopeMinWindowSessions = 200

Write-Host "`n=== UIApp restart soak ($Sessions sessions) ===" -ForegroundColor Cyan

$pythonCmd = Find-Python
$uiApp = Find-UIApp -ScriptDir $scriptDir -Config $Config

if ($Sessions - $WarmupSessions -lt 16) {
    Write-Error "-Sessions must exceed -WarmupSessions ($WarmupSessions) by at least 16"
    exit 1
}
$windowStart = [math]::Max($WarmupSessions, [math]::Min([math]::Floor($Sessions / 2), $Sessions - $MinWindowSessions))

if (-not $OutputRoot) {
    $OutputRoot = Join-Path $env:TEMP "dd-restart-soak"
}
# UIApp runs from its own folder: give it absolute paths.
$OutputRoot = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputRoot)
$runDir = Join-Path $OutputRoot (Get-Date -Format 'yyyyMMdd_HHmmss')
$pprofDir = Join-Path $runDir "pprof"
$logDir = Join-Path $runDir "logs"
$reportPath = Join-Path $runDir "soak.csv"
New-Item -ItemType Directory -Force -Path $pprofDir, $logDir | Out-Null
Write-Host "Run folder: $runDir" -ForegroundColor Gray

$psi = [System.Diagnostics.ProcessStartInfo]::new()
$psi.FileName = $uiApp
$psi.UseShellExecute = $false
$psi.WindowStyle = [System.Diagnostics.ProcessWindowStyle]::Hidden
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

# -- Resource growth -------------------------------------------------------------
# The window is the second half of the sessions, extended to the last
# $MinWindowSessions after warm-up in short runs. Both checks use lowest values,
# which ignore transient peaks:
#   - the lowest value of the window's second half may exceed the lowest value of its
#     first half by at most the tolerance; a failure names the first session over it;
#   - the least-squares slope of the lowest values of 8 equal blocks may not exceed
#     the per-session limit, on windows of at least $SlopeMinWindowSessions. Shorter
#     windows still hold one-time growth (+3 handles between sessions 11 and 50 in
#     every run), so their slope is only printed.
$window = @($rows | Where-Object { [int]$_.session -gt $windowStart })
if ($window.Count -ge 16) {
    $half = [math]::Floor($window.Count / 2)
    $blockSize = [math]::Floor($window.Count / 8)
    $checkSlope = $window.Count -ge $SlopeMinWindowSessions
    $categories = @(
        @{ Name = "threads";       Column = "threads";       Tolerance = $ThreadTolerance;       Slope = $ThreadSlopeLimit },
        @{ Name = "handles";       Column = "handles";       Tolerance = $HandleTolerance;       Slope = $HandleSlopeLimit },
        @{ Name = "private bytes"; Column = "private_bytes"; Tolerance = $PrivateToleranceBytes; Slope = $PrivateSlopeLimitBytes }
    )
    foreach ($category in $categories) {
        $column = $category.Column
        $values = [long[]]@($window | ForEach-Object { [long]$_.$column })
        $first = ($values[0..($half - 1)] | Measure-Object -Minimum).Minimum
        $last = ($values[$half..($values.Count - 1)] | Measure-Object -Minimum).Minimum
        $limit = $first + $category.Tolerance

        $xs = @()
        $ys = @()
        for ($b = 0; $b -lt 8; $b++) {
            $xs += [double]$window[$b * $blockSize + [math]::Floor($blockSize / 2)].session
            $ys += [double]($values[($b * $blockSize)..(($b + 1) * $blockSize - 1)] | Measure-Object -Minimum).Minimum
        }
        $xMean = ($xs | Measure-Object -Average).Average
        $yMean = ($ys | Measure-Object -Average).Average
        $num = 0.0
        $den = 0.0
        for ($i = 0; $i -lt 8; $i++) {
            $num += ($xs[$i] - $xMean) * ($ys[$i] - $yMean)
            $den += ($xs[$i] - $xMean) * ($xs[$i] - $xMean)
        }
        $slope = [math]::Round($num / $den, 4)

        $range = "sessions $($window[0].session)-$($window[-1].session)"
        $slopeText = if ($checkSlope) { "slope $slope per session, limit $($category.Slope)" } else { "slope $slope per session, not checked" }
        $detail = "$range, first-half min $first, second-half min $last, tolerance $($category.Tolerance), $slopeText"
        if ($last -gt $limit) {
            $over = $window | Where-Object { [long]$_.$column -gt $limit } | Select-Object -First 1
            Assert $false "$($category.Name) grew from session $($over.session): $($over.$column) > $limit ($detail)"
        } elseif ($checkSlope -and $slope -gt $category.Slope) {
            Assert $false "$($category.Name) grew by $slope per session over $range ($detail)"
        } else {
            Assert $true "$($category.Name) stable ($detail)"
        }
    }
} else {
    Assert $false "At least 16 sessions in the growth window ($($window.Count))"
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
