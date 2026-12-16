# Shared helpers for RUM scenario integration tests.
# Dot-source this file from the test scripts.

$script:passed = 0
$script:failed = 0
$script:failures = @()

function Assert($condition, [string]$message) {
    if ($condition) {
        Write-Host "  PASS: $message" -ForegroundColor Green
        $script:passed++
    } else {
        Write-Host "  FAIL: $message" -ForegroundColor Red
        $script:failed++
        $script:failures += $message
    }
}

function Find-Python {
    # CI (actions/setup-python) puts python on PATH directly; local dev uses 'py -3'
    try {
        $ver = & python --version 2>&1
        if ($LASTEXITCODE -eq 0) {
            Write-Host "Python: $ver" -ForegroundColor Gray
            return "python"
        }
    } catch {}

    try {
        $ver = & py -3 --version 2>&1
        if ($LASTEXITCODE -eq 0) {
            Write-Host "Python: $ver" -ForegroundColor Gray
            return "py -3"
        }
    } catch {}

    Write-Host "ERROR: Python 3 not found. Install Python 3 first." -ForegroundColor Red
    exit 1
}

function Invoke-PprofLabels([string]$scriptDir, [string]$pythonCmd, [string]$pprofPath) {
    $args_ = @((Join-Path $scriptDir "pprof_utils.py"), "labels", $pprofPath)
    $jsonOutput = & {
        $ErrorActionPreference = 'SilentlyContinue'
        if ($pythonCmd -eq "py -3") {
            & py -3 @args_ 2>$null
        } else {
            & $pythonCmd @args_ 2>$null
        }
    }
    if ($LASTEXITCODE -ne 0) { return $null }
    return $jsonOutput
}

function Assert-RumScenarioOutput([string]$pprofDir, [string]$pythonCmd, [string]$rumSessionId, [int]$iterations) {
    $pprofFiles = @(Get-ChildItem -LiteralPath $pprofDir -Filter "*.pprof" -File)
    Assert ($pprofFiles.Count -gt 0) "At least one .pprof file was written ($($pprofFiles.Count) found)"

    $sampleCount = 0
    $obsoleteLabels = 0
    foreach ($file in $pprofFiles) {
        $jsonOutput = Invoke-PprofLabels $PSScriptRoot $pythonCmd $file.FullName
        if ($null -eq $jsonOutput) {
            Assert $false "Failed to decode $($file.Name)"
            continue
        }
        # Windows PowerShell 5.1 emits the entire JSON array as one pipeline object.
        $samples = ConvertFrom-Json -InputObject ($jsonOutput -join "`n")
        foreach ($sample in $samples) {
            ++$sampleCount
            if ($sample.labels.PSObject.Properties['rum.view_id'] -or
                $sample.labels.PSObject.Properties['trace endpoint']) {
                ++$obsoleteLabels
            }
        }
    }
    Assert ($sampleCount -gt 0) "Parsed samples from pprof files ($sampleCount total)"
    Assert ($obsoleteLabels -eq 0) "No samples carry obsolete RUM view labels ($obsoleteLabels found)"

    # UTC timestamps and collision indices are zero-padded. A rotation may span files.
    $companions = @(Get-ChildItem -LiteralPath $pprofDir -Filter "*.rum-views.json" -File | Sort-Object Name)
    Assert ($companions.Count -gt 0) "At least one .rum-views.json file was written"
    $expectedIds = @($rumSessionId, "99999999-2222-3333-4444-555555555555")
    $recordCount = 0
    $previousEnd = 0
    foreach ($file in $companions) {
        $profilePath = $file.FullName -replace '\.rum-views\.json$', '.zstd.pprof'
        Assert (Test-Path -LiteralPath $profilePath -PathType Leaf) "$($file.Name) has a matching profile"
        $metadata = Get-Content -LiteralPath $file.FullName -Raw | ConvertFrom-Json
        Assert ($metadata.views -is [array] -and $metadata.views.Count -eq 0) "$($file.Name) contains an empty views array"
        Assert ($metadata.sessions -is [array]) "$($file.Name) contains a sessions array"
        foreach ($record in $metadata.sessions) {
            $expectedId = $expectedIds[$recordCount % 2]
            ++$recordCount
            Assert ($record.sessionId -eq $expectedId) "Record $recordCount expects session $expectedId (got $($record.sessionId))"
            $start = $record.startClocks.timeStamp
            $duration = $record.duration
            $valid = ($start -is [long] -or $start -is [int]) -and $start -gt 0 -and
                     ($duration -is [long] -or $duration -is [int]) -and $duration -gt 0
            Assert $valid "Record $recordCount has positive integer timestamp and duration"
            if ($valid) {
                Assert ($start -ge $previousEnd) "Record $recordCount starts at or after the previous session ended"
                $previousEnd = $start + $duration
            }
        }
    }
    Assert ($recordCount -eq (2 * $iterations)) "Exactly two completed sessions per iteration ($recordCount total)"
}

function Show-TestSummary {
    Write-Host ""
    Write-Host "-- Results --" -ForegroundColor Cyan
    Write-Host "  Passed: $($script:passed)" -ForegroundColor Green
    Write-Host "  Failed: $($script:failed)" -ForegroundColor $(if ($script:failed -gt 0) { "Red" } else { "Green" })

    if ($script:failed -gt 0) {
        Write-Host ""
        Write-Host "Failures:" -ForegroundColor Red
        foreach ($f in $script:failures) {
            Write-Host "  - $f" -ForegroundColor Red
        }
    }

    Write-Host ""
    if ($script:failed -gt 0) {
        Write-Host "FAILED" -ForegroundColor Red
    } else {
        Write-Host "ALL PASSED" -ForegroundColor Green
    }

    return $script:failed
}
