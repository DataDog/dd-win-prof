# Integration test for Runner scenario 5 with backend upload validation.
# Requires a real API key and Datadog agent URL.
#
# Validates everything in test_rum_scenario.ps1 PLUS:
#   - Profile was successfully sent to the backend (HTTP 200 in logs)
#
# Usage:
#   .\test_rum_scenario_send.ps1 -Url http://localhost:8126 -ApiKey <key>
#   .\test_rum_scenario_send.ps1 -Url http://localhost:8126 -ApiKey <key> -Config Release

[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string]$Url,

    [Parameter(Mandatory)]
    [string]$ApiKey,

    [ValidateSet("Debug", "Release", "Auto")]
    [string]$Config = "Auto",
    [int]$Iterations = 3
)

$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Definition
$runnerDir = Join-Path $scriptDir "..\Runner"

. (Join-Path $scriptDir "rum_test_helpers.ps1")

# -- Check prerequisites ------------------------------------------------------

Write-Host "`n=== RUM Scenario 5 Integration Test (with send) ===" -ForegroundColor Cyan
Write-Host ""

$pythonCmd = Find-Python

. (Join-Path $runnerDir "find-runner.ps1")
$runner = Find-Runner -ScriptDir $runnerDir -Config $Config

# -- Setup temp directories ----------------------------------------------------

$testRoot = Join-Path $env:TEMP "dd-rum-integration-test-send-$(Get-Date -Format 'yyyyMMddHHmmss')"
$pprofDir = Join-Path $testRoot "pprof"
$logDir   = Join-Path $testRoot "logs"

New-Item -ItemType Directory -Force -Path $pprofDir | Out-Null
New-Item -ItemType Directory -Force -Path $logDir   | Out-Null

Write-Host "Pprof dir : $pprofDir" -ForegroundColor Gray
Write-Host "Log dir   : $logDir"   -ForegroundColor Gray
Write-Host ""

# -- Run Runner scenario 5 ----------------------------------------------------

$rumAppId     = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"
$rumSessionId = "11111111-2222-3333-4444-555555555555"

$env:DD_TRACE_LOG_DIRECTORY = $logDir

$runnerArgs = @(
    "--scenario",       5,
    "--iterations",     $Iterations,
    "--noenvvars",
    "--url",            $Url,
    "--apikey",         $ApiKey,
    "--pprofdir",       $pprofDir,
    "--rum-app-id",     $rumAppId,
    "--rum-session-id", $rumSessionId
)

Write-Host "Running: $runner $($runnerArgs -join ' ')" -ForegroundColor Yellow
Write-Host ""

& $runner @runnerArgs
$runnerExit = $LASTEXITCODE

Remove-Item Env:\DD_TRACE_LOG_DIRECTORY -ErrorAction SilentlyContinue

Write-Host ""
Write-Host "-- Assertions --" -ForegroundColor Cyan

Assert ($runnerExit -eq 0) "Runner exited with code 0 (got $runnerExit)"

# -- Validate log file --------------------------------------------------------

$logFiles = Get-ChildItem -Path $logDir -Filter "DD-InprocProfiler-*.log" -ErrorAction SilentlyContinue
Assert ($logFiles.Count -gt 0) "Profiler log file exists ($($logFiles.Count) found)"

if ($logFiles.Count -gt 0) {
    $logContent = Get-Content $logFiles[0].FullName -Raw

    $wroteMatch = $logContent | Select-String "C profile #[0-9]+.*compressed bytes: [1-9][0-9]*"
    Assert ($null -ne $wroteMatch) "Log contains a serialized C profile"

    $lastExportMatch = $logContent | Select-String "C profile #[0-9]+ final, compressed bytes:"
    Assert ($null -ne $lastExportMatch) "Log contains the final C profile export"

    # Send validation: check that the profile was accepted by the backend (2xx)
    $sendSuccessMatch = $logContent | Select-String "Successfully sent profile, HTTP 2\d{2}"
    Assert ($null -ne $sendSuccessMatch) "Log contains successful profile send (HTTP 2xx)"

    $sendErrorMatch = $logContent | Select-String "Send profile failed"
    Assert ($null -eq $sendErrorMatch) "No 'Send profile failed' errors in log"
}

Assert-RumScenarioOutput $pprofDir $pythonCmd $rumSessionId $Iterations

# -- Summary & cleanup --------------------------------------------------------

$failCount = Show-TestSummary

try {
    Remove-Item -Recurse -Force $testRoot -ErrorAction SilentlyContinue
} catch {
    Write-Host "  WARN: Could not clean up $testRoot" -ForegroundColor Yellow
}

exit $failCount
