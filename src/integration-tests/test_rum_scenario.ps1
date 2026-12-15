# Integration test for Runner scenario 5 (RUM session rotation).
# Does NOT require an API key or network access -- validates local pprof/JSON output only.
#
# Validates:
#   1. Runner exits cleanly
#   2. Profiler log contains successful pprof write messages
#   3. Pprof file(s) contain samples without obsolete RUM view labels
#   4. JSON file(s) contain expected session records
#
# Prerequisites:
#   - Runner.exe built (Debug or Release)
#   - Python 3 with lz4, zstandard, protobuf, grpcio-tools installed
#     (run: pip install -r requirements.txt)
#
# Usage:
#   .\test_rum_scenario.ps1
#   .\test_rum_scenario.ps1 -Config Release
#   .\test_rum_scenario.ps1 -Iterations 3
#   .\test_rum_scenario.ps1 -KeepArtifacts

[CmdletBinding()]
param(
    [ValidateSet("Debug", "Release", "Auto")]
    [string]$Config = "Auto",
    [int]$Iterations = 3,
    [string]$RunnerPath = '',
    [switch]$KeepArtifacts
)

$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Definition
$runnerDir = Join-Path $scriptDir "..\Runner"

. (Join-Path $scriptDir "rum_test_helpers.ps1")

# -- Check prerequisites ------------------------------------------------------

Write-Host "`n=== RUM Scenario 5 Integration Test (local) ===" -ForegroundColor Cyan
Write-Host ""

$pythonCmd = Find-Python

. (Join-Path $runnerDir "find-runner.ps1")
$runner = if ($RunnerPath) { (Resolve-Path -LiteralPath $RunnerPath).Path } else { Find-Runner -ScriptDir $runnerDir -Config $Config }

# -- Setup temp directories ----------------------------------------------------

$testRoot = Join-Path $env:TEMP "dd-rum-integration-test-$(Get-Date -Format 'yyyyMMddHHmmss')"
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

$previousLogDirectory = $env:DD_TRACE_LOG_DIRECTORY
$previousExportEnabled = $env:DD_INTERNAL_PROFILING_EXPORT_ENABLED
$env:DD_TRACE_LOG_DIRECTORY = $logDir
$env:DD_INTERNAL_PROFILING_EXPORT_ENABLED = '0'

$runnerArgs = @(
    "--scenario",       5,
    "--iterations",     $Iterations,
    "--pprofdir",       $pprofDir,
    "--rum-app-id",     $rumAppId,
    "--rum-session-id", $rumSessionId
)

Write-Host "Running: $runner $($runnerArgs -join ' ')" -ForegroundColor Yellow
Write-Host ""

try {
    & $runner @runnerArgs
    $runnerExit = $LASTEXITCODE
} finally {
    $env:DD_TRACE_LOG_DIRECTORY = $previousLogDirectory
    $env:DD_INTERNAL_PROFILING_EXPORT_ENABLED = $previousExportEnabled
}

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
}

# -- Validate pprof content ----------------------------------------------------

$pprofFiles = Get-ChildItem -Path $pprofDir -Filter "*.pprof" -ErrorAction SilentlyContinue
Assert ($pprofFiles.Count -gt 0) "At least one .pprof file was written ($($pprofFiles.Count) found)"

$allSamples = @()

foreach ($pprofFile in $pprofFiles) {
    $jsonOutput = Invoke-PprofLabels $scriptDir $pythonCmd $pprofFile.FullName
    if ($null -eq $jsonOutput) {
        Assert $false "Failed to decode $($pprofFile.Name)"
        continue
    }
    $allSamples += @($jsonOutput | ConvertFrom-Json)
}

Assert ($allSamples.Count -gt 0) "Parsed samples from pprof files ($($allSamples.Count) total)"

$samplesWithViewLabels = @($allSamples | Where-Object {
    $_.labels.PSObject.Properties['rum.view_id'] -or $_.labels.PSObject.Properties['trace endpoint']
})
Assert ($samplesWithViewLabels.Count -eq 0) "No samples carry obsolete RUM view labels"

# -- Validate .rum-views.json content ------------------------------------------

$rumSessionId2 = "99999999-2222-3333-4444-555555555555"

$jsonFiles = Get-ChildItem -Path $pprofDir -Filter "*.rum-views.json" -ErrorAction SilentlyContinue
Assert ($jsonFiles.Count -gt 0) "At least one .rum-views.json file was written ($($jsonFiles.Count) found)"

$allSessionEntries = @()

foreach ($jsonFile in $jsonFiles) {
    $rumData = Get-Content $jsonFile.FullName -Raw | ConvertFrom-Json
    $profile = $jsonFile.FullName -replace '\.rum-views\.json$', '.zstd.pprof'
    Assert (Test-Path -LiteralPath $profile -PathType Leaf) "$($jsonFile.Name) has a matching profile"
    Assert ($rumData.views -is [array] -and $rumData.views.Count -eq 0) "$($jsonFile.Name) contains an empty views array"
    Assert ($rumData.sessions -is [array]) "$($jsonFile.Name) contains a sessions array"
    if ($null -ne $rumData.sessions) {
        $allSessionEntries += $rumData.sessions
    }
}

# -- Validate session records --------------------------------------------------

Assert ($allSessionEntries.Count -eq (2 * $Iterations)) `
    "Exactly two completed sessions per iteration ($($allSessionEntries.Count) total)"

$s1Records = @($allSessionEntries | Where-Object { $_.sessionId -eq $rumSessionId })
Assert ($s1Records.Count -eq $Iterations) `
    "Session S1 ($rumSessionId) has completed records ($($s1Records.Count) found, expected $Iterations)"

foreach ($s1 in $s1Records) {
    Assert ($s1.duration -gt 0) `
        "Session S1 record has positive duration (got $($s1.duration))"
    Assert ($s1.startClocks.timeStamp -gt 0) `
        "Session S1 record has positive timestamp (got $($s1.startClocks.timeStamp))"
}

$s2Records = @($allSessionEntries | Where-Object { $_.sessionId -eq $rumSessionId2 })
Assert ($s2Records.Count -eq $Iterations) `
    "Session S2 ($rumSessionId2) has completed records ($($s2Records.Count) found, expected $Iterations)"

foreach ($s2 in $s2Records) {
    Assert ($s2.duration -gt 0) `
        "Session S2 record has positive duration (got $($s2.duration))"
    Assert ($s2.startClocks.timeStamp -gt 0) `
        "Session S2 record has positive timestamp (got $($s2.startClocks.timeStamp))"
}

# -- Summary & cleanup --------------------------------------------------------

$failCount = Show-TestSummary

if ($KeepArtifacts) {
    Write-Host ""
    Write-Host "Artifacts kept at:" -ForegroundColor Cyan
    Write-Host "  Pprof : $pprofDir" -ForegroundColor Gray
    Write-Host "  Logs  : $logDir"   -ForegroundColor Gray
} else {
    try {
        Remove-Item -Recurse -Force $testRoot -ErrorAction SilentlyContinue
    } catch {
        Write-Host "  WARN: Could not clean up $testRoot" -ForegroundColor Yellow
    }
}

exit $failCount
