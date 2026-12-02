# Windows integration validation. Prerequisites: docs/libdd-c-integration.md.
# No credentials, external HTTP uploads, shared worker edits or SDK source changes.
param(
    [string]$Configuration = 'Release',
    [string]$LibddCSourceDir = '',
    [string]$LibdatadogSourceDir = '',
    [string]$TestZstdSourceDir = '',
    [string]$ProfAnalyze = 'prof-analyze',
    [string]$ProfileCheck = 'libdd-c-profile-check'
)
$ErrorActionPreference = 'Stop'
foreach ($tool in @($ProfAnalyze, $ProfileCheck)) {
    if (-not (Get-Command $tool -CommandType Application -ErrorAction SilentlyContinue)) { throw "Missing $tool; build the prof-correctness validation tools first." }
}
$pwsh = Get-Command pwsh.exe -CommandType Application -ErrorAction SilentlyContinue
if (-not $pwsh) { throw 'PowerShell 7+ (pwsh.exe) is required for UI-hang integration validation; install it and retry.' }
$pwshPath = $pwsh.Source
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root 'build-libdd-c'
$sdkBuild = Join-Path $root 'build-libdd-c-sdk'
$consumer = Join-Path $root 'build-libdd-c-consumer'
$stage = Join-Path $root 'build-libdd-c-stage'
$capture = Join-Path $root 'build-libdd-c-capture'
function Run([string]$exe, [string[]]$arguments) {
    Write-Host ("RUN " + $exe + " " + ($arguments -join ' '))
    & $exe @arguments
    if ($LASTEXITCODE -ne 0) { throw "${exe} failed with exit code $LASTEXITCODE" }
}
function Assert-NoLibdatadogFiles([string]$path) {
    $bad = @(Get-ChildItem $path -Recurse -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -match 'datadog_profiling_ffi|libdatadog' })
    if ($bad.Count -gt 0) { throw "Unexpected libdatadog file artifact: $($bad.FullName -join ', ')" }
}
function Assert-NoLibdatadogBuildOrExport([string]$buildTree, [string]$installTree) {
    $depsDir = Join-Path $buildTree '_deps'
    if (Test-Path $depsDir) {
        $ldDeps = @(Get-ChildItem $depsDir -Directory -Filter 'libdatadog*' -ErrorAction SilentlyContinue)
        if ($ldDeps.Count -gt 0) { throw "Unexpected libdatadog fetch directory in ${buildTree}: $($ldDeps.FullName -join ', ')" }
    }
    $vcxprojFiles = @(Get-ChildItem $buildTree -Recurse -Filter '*.vcxproj' | Where-Object { $_.FullName -notmatch '-subbuild|CMakeFiles' })
    $refs = @(Select-String -Path $vcxprojFiles -Pattern 'datadog_profiling_ffi|libdatadog|StandaloneHttpExporterLibDatadog' -ErrorAction SilentlyContinue)
    if ($refs.Count -gt 0) { throw "Build/link inputs reference libdatadog in ${buildTree}: $($refs[0].Path):$($refs[0].LineNumber)" }
    $disabledRef = @(Select-String -Path $vcxprojFiles -Pattern 'StandaloneHttpExporterDisabled\.cpp' -ErrorAction SilentlyContinue)
    if ($disabledRef.Count -eq 0) { throw "Expected StandaloneHttpExporterDisabled.cpp in ${buildTree}" }
    if ($installTree -and (Test-Path $installTree)) {
        Assert-NoLibdatadogFiles $installTree
        $cmakeFiles = @(Get-ChildItem $installTree -Recurse -Filter '*.cmake' -ErrorAction SilentlyContinue)
        if ($cmakeFiles.Count -gt 0) {
            $cmakeRefs = @(Select-String -Path $cmakeFiles -Pattern 'datadog_profiling_ffi|libdatadog' -ErrorAction SilentlyContinue)
            if ($cmakeRefs.Count -gt 0) { throw "Exported CMake files reference libdatadog in ${installTree}: $($cmakeRefs[0].Path):$($cmakeRefs[0].LineNumber)" }
        }
    }
}
# Fresh stage/capture only; never delete unrelated checkout/build directories.
foreach ($dir in @($stage, $capture)) {
    if (Test-Path $dir) { Remove-Item $dir -Recurse -Force }
    New-Item $dir -ItemType Directory -Force | Out-Null
}

# ---------------------------------------------------------------------------
# 1. Standalone build (DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER=ON, libdatadog v51.0.0)
# ---------------------------------------------------------------------------
$standaloneArgs = @(
    '-S', $root, '-B', $build, '-G', 'Visual Studio 17 2022', '-A', 'x64',
    '-DDD_WIN_PROF_DEVELOPMENT=OFF', '-DDD_WIN_PROF_ENABLE_STANDALONE_EXPORTER=ON',
    '-DDD_WIN_PROF_BUILD_TESTS=ON', '-DDD_WIN_PROF_BUILD_RUNNER=ON', '-DDD_WIN_PROF_BUILD_UIAPP=ON',
    '-DDD_WIN_PROF_BUILD_INJECTOR=OFF', '-DDD_WIN_PROF_BUILD_OBFUSCATION=OFF', '-DDD_WIN_PROF_BUILD_INSTALL=ON',
    "-DDD_WIN_PROF_LIBDD_C_SOURCE_DIR=$LibddCSourceDir",
    "-DDDC_PROFILING_TEST_ZSTD_SOURCE_DIR=$TestZstdSourceDir",
    '-DDDC_PROFILING_BUILD_TESTS=ON', '-DDDC_PROFILING_BUILD_EXAMPLES=ON'
)
if ($LibdatadogSourceDir) {
    $standaloneArgs += "-DDD_WIN_PROF_LIBDATADOG_SOURCE_DIR=$LibdatadogSourceDir"
}
Run 'cmake' $standaloneArgs
$runnerOutput = Join-Path $build "src/Runner/$Configuration"
if (Test-Path $runnerOutput -PathType Leaf) { Remove-Item $runnerOutput -Force }
Run 'cmake' @('--build', $build, '--config', $Configuration, '--parallel', '4')
Run 'ctest' @('--test-dir', (Join-Path $build 'libdd-c-profiling'), '-C', $Configuration, '--output-on-failure')
$uiAppOutput = Join-Path $build "src/UIApp/$Configuration"
Run (Join-Path $build "src/Tests/$Configuration/Tests.exe") @('--gtest_color=no', "--gtest_output=xml:$(Join-Path $capture 'native-tests.xml')")
Run 'cmake' @('--install', $build, '--config', $Configuration, '--prefix', $stage)
# Standalone install must include both libdd-c and libdatadog license notices, and no dynamic libdatadog DLL.
foreach ($requiredNotice in @('licenses/libdd-c/LICENSE', 'licenses/libdd-c/NOTICE', 'licenses/libdd-c/LICENSE-3rdparty.csv', 'licenses/libdatadog/LICENSE', 'licenses/libdatadog/NOTICE', 'licenses/libdatadog/LICENSE-3rdparty.csv')) {
    if (-not (Test-Path (Join-Path $stage $requiredNotice))) { throw "Missing required standalone install license file: $requiredNotice" }
}
$standaloneDlls = @(Get-ChildItem $stage -Recurse -Filter 'datadog_profiling_ffi.dll' -ErrorAction SilentlyContinue)
if ($standaloneDlls.Count -gt 0) { throw "Unexpected dynamic libdatadog DLL in standalone stage: $($standaloneDlls.FullName -join ', ')" }

# ---------------------------------------------------------------------------
# 2. Exporter-free SDK build (DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER=OFF)
# ---------------------------------------------------------------------------
Run 'cmake' @('-S', $root, '-B', $sdkBuild, '-G', 'Visual Studio 17 2022', '-A', 'x64',
    '-DDD_WIN_PROF_DEVELOPMENT=OFF', '-DDD_WIN_PROF_ENABLE_STANDALONE_EXPORTER=OFF',
    '-DDD_WIN_PROF_BUILD_TESTS=ON', '-DDD_WIN_PROF_BUILD_RUNNER=OFF', '-DDD_WIN_PROF_BUILD_UIAPP=OFF',
    '-DDD_WIN_PROF_BUILD_INJECTOR=OFF', '-DDD_WIN_PROF_BUILD_OBFUSCATION=OFF', '-DDD_WIN_PROF_BUILD_INSTALL=ON',
    "-DDD_WIN_PROF_LIBDD_C_SOURCE_DIR=$LibddCSourceDir",
    '-DDDC_PROFILING_BUILD_TESTS=OFF', '-DDDC_PROFILING_BUILD_EXAMPLES=OFF')
Run 'cmake' @('--build', $sdkBuild, '--config', $Configuration, '--parallel', '4')
Run (Join-Path $sdkBuild "src/Tests/$Configuration/Tests.exe") @('--gtest_color=no', "--gtest_output=xml:$(Join-Path $capture 'sdk-native-tests.xml')")
$sdkStage = Join-Path $stage 'sdk-install'
Run 'cmake' @('--install', $sdkBuild, '--config', $Configuration, '--prefix', $sdkStage)
Assert-NoLibdatadogBuildOrExport $sdkBuild $sdkStage
if (Test-Path (Join-Path $sdkStage 'licenses/libdatadog')) { throw 'Unexpected licenses/libdatadog in exporter-free SDK install' }

# Build as a source SDK dependency with development options OFF and exporter explicitly OFF.
Run 'cmake' @('-S', (Join-Path $root 'e2e-tests/consumer'), '-B', $consumer, '-G', 'Visual Studio 17 2022', '-A', 'x64',
    "-DDD_WIN_PROF_SOURCE_DIR=$root", '-DDD_WIN_PROF_DEVELOPMENT=OFF', '-DDD_WIN_PROF_BUILD_INSTALL=OFF',
    '-DDD_WIN_PROF_ENABLE_STANDALONE_EXPORTER=OFF',
    "-DDD_WIN_PROF_LIBDD_C_SOURCE_DIR=$LibddCSourceDir",
    '-DDDC_PROFILING_BUILD_TESTS=OFF', '-DDDC_PROFILING_BUILD_EXAMPLES=OFF')
Run 'cmake' @('--build', $consumer, '--config', $Configuration, '--target', 'consumer', 'consumer-c', '--parallel', '4')
$env:DD_C_AGGREGATION_CAPTURE_DIR = $capture
try { Run (Join-Path $consumer "$Configuration/consumer.exe") @() }
finally { Remove-Item Env:DD_C_AGGREGATION_CAPTURE_DIR -ErrorAction SilentlyContinue }
Run (Join-Path $consumer "$Configuration/consumer-c.exe") @()
Run 'cmake' @('--install', $consumer, '--config', $Configuration, '--prefix', (Join-Path $stage 'consumer'))
Assert-NoLibdatadogFiles (Join-Path $consumer $Configuration)
Assert-NoLibdatadogBuildOrExport $consumer (Join-Path $stage 'consumer')
Run 'cmake' @('-S', (Join-Path $root 'e2e-tests/consumer/downstream'), '-B', (Join-Path $root 'build-libdd-c-downstream'),
    '-G', 'Visual Studio 17 2022', '-A', 'x64', "-DDD_WIN_PROF_CONSUMER_PREFIX=$(Join-Path $stage 'consumer')")
Run 'cmake' @('--build', (Join-Path $root 'build-libdd-c-downstream'), '--config', $Configuration)

# ---------------------------------------------------------------------------
# 3. Binary / symbol / CRT / import / export audits
# ---------------------------------------------------------------------------
$dumpbin = Get-Command dumpbin.exe -ErrorAction SilentlyContinue
if (-not $dumpbin) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    $dumpbinPath = Get-ChildItem (Join-Path $vs 'VC/Tools/MSVC/*/bin/Hostx64/x64/dumpbin.exe') | Sort-Object FullName -Descending | Select-Object -First 1 -ExpandProperty FullName
} else { $dumpbinPath = $dumpbin.Source }
if (-not $dumpbinPath) { throw 'dumpbin.exe not found; dependency validation incomplete' }
$profilingArchives = @(
    (Join-Path $build "libdd-c-profiling/$Configuration/ddc_profiling.lib"),
    (Join-Path $build "libdd-c-profiling/private-dependencies/$Configuration/ddc_private_dependencies.lib")
)
$symbols = @(foreach ($archive in $profilingArchives) {
    & $dumpbinPath /SYMBOLS $archive
    if ($LASTEXITCODE -ne 0) { throw "dumpbin archive symbol inspection failed: $archive" }
})
$definitions = @($symbols | Where-Object { $_ -match 'External' -and $_ -notmatch '\bUNDEF\b' } | ForEach-Object {
    if ($_ -match '\|\s+(\S+)') { $Matches[1] }
})
$unexpectedSymbols = @($definitions | Where-Object { $_ -notmatch '^_?(ddc_profile_|ddc_pa_)|^__|^@|^\?\?_C@' })
if ($unexpectedSymbols.Count -gt 0) { throw "Unprefixed archive definitions: $($unexpectedSymbols -join ', ')" }
Write-Host "PASS: $($definitions.Count) archive definitions use private libdd-c namespaces or compiler-reserved names"

# Neither standalone nor SDK dd-win-prof.dll may leak libdd-c or libdatadog symbols as exports.
foreach ($entry in @(@('standalone', (Join-Path $build "src/dd-win-prof/$Configuration/dd-win-prof.dll")), @('sdk', (Join-Path $sdkBuild "src/dd-win-prof/$Configuration/dd-win-prof.dll")))) {
    $exports = & $dumpbinPath /EXPORTS $entry[1]
    if ($LASTEXITCODE -ne 0 -or ($exports -join "`n") -match '\b(ddc_|pa_|ddpa_|ZSTD_|pb_|ddog_)') { throw "Dependency symbols leaked through $($entry[0]) profiler DLL exports" }
    $exports | Set-Content (Join-Path $capture "$($entry[0])-dll-exports.txt")
}

# Verify SDK dd-win-prof.dll does not contain statically linked libdatadog symbols.
$sdkDllBytes = [IO.File]::ReadAllBytes((Join-Path $sdkBuild "src/dd-win-prof/$Configuration/dd-win-prof.dll"))
$sdkDllAscii = [Text.Encoding]::ASCII.GetString($sdkDllBytes)
if ($sdkDllAscii -match 'ddog_prof_Exporter|ddog_prof_EncodedProfile_from_bytes|datadog_profiling_ffi') {
    throw 'SDK dd-win-prof.dll contains libdatadog strings/symbols (possible static link leak)'
}
Write-Host 'PASS: SDK dd-win-prof.dll contains no static libdatadog symbols'

$crt = @{}
$dependencyProjects = @('libdd-c-profiling/ddc_profiling.vcxproj', 'libdd-c-profiling/private-dependencies/ddc_private_dependencies.vcxproj')
foreach ($project in ($dependencyProjects + @('src/dd-win-prof/dd-win-prof.vcxproj'))) {
    $xml = Get-Content (Join-Path $build $project) -Raw
    $crt[$project] = @([regex]::Matches($xml, '<RuntimeLibrary>([^<]+)</RuntimeLibrary>') | ForEach-Object { $_.Groups[1].Value })
}
foreach ($project in $dependencyProjects) {
    if (-not $crt[$project].Count -or
        ($crt[$project] -join ',') -ne ($crt['src/dd-win-prof/dd-win-prof.vcxproj'] -join ',')) {
        throw "libdd-c and native profiler MSVC CRT selections differ: $project"
    }
}
$crt | ConvertTo-Json | Set-Content (Join-Path $capture 'crt-audit.json')
$directives = @(foreach ($archive in $profilingArchives) {
    & $dumpbinPath /DIRECTIVES $archive
    if ($LASTEXITCODE -ne 0) { throw "dumpbin CRT directive inspection failed: $archive" }
})
$directives | Set-Content (Join-Path $capture 'libdd-c-directives.txt')
foreach ($binary in @(
    (Join-Path $build "src/dd-win-prof/$Configuration/dd-win-prof.dll"),
    (Join-Path $build "src/Tests/$Configuration/Tests.exe"),
    (Join-Path $uiAppOutput "UIApp.exe"),
    (Join-Path $sdkBuild "src/dd-win-prof/$Configuration/dd-win-prof.dll"),
    (Join-Path $consumer "$Configuration/consumer.exe"),
    (Join-Path $consumer "$Configuration/consumer-c.exe")
)) {
    $imports = & $dumpbinPath /DEPENDENTS $binary
    if ($LASTEXITCODE -ne 0) { throw "dumpbin failed for $binary" }
    $imports | Write-Host
    $dependencyNames = @($imports | Where-Object { $_ -match '^\s+\S+\.dll\s*$' } | ForEach-Object { $_.Trim() })
    if (($dependencyNames -join "`n") -match 'datadog_profiling_ffi|libdatadog|ddc_profiling|libdd-c|zstd|nanopb') { throw "Unexpected profiling dependency DLL in $binary" }
    $tag = if ($binary.StartsWith($sdkBuild)) { 'sdk-' } else { '' }
    $imports | Set-Content (Join-Path $capture ($tag + (Split-Path -Leaf $binary) + '-imports.txt'))
}

# ---------------------------------------------------------------------------
# 4. Standalone local capture, consumer isolation script, Python wire checks,
#    prof-correctness, RUM and UI-hang checks
# ---------------------------------------------------------------------------
$previousExport = $env:DD_INTERNAL_PROFILING_EXPORT_ENABLED
$env:DD_INTERNAL_PROFILING_EXPORT_ENABLED = '0'
try { Run (Join-Path $build "src/Runner/$Configuration/Runner.exe") @('--scenario', '1', '--iterations', '5', '--symbolize', '--pprofdir', (Join-Path $capture 'standalone')) }
finally { $env:DD_INTERNAL_PROFILING_EXPORT_ENABLED = $previousExport }
if (-not (Test-Path (Join-Path $root '.git'))) { Run 'git' @('init', $root) }
$consumerArguments = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $root 'scripts/test-consumer.ps1'),
    '-Config', $Configuration, '-WorkDir', (Join-Path (Split-Path -Parent $root) "$(Split-Path -Leaf $root)-libdd-c-ci-consumer"))
if ($LibddCSourceDir) { $consumerArguments += @('-LibddCSourceDir', $LibddCSourceDir) }
Run 'powershell' $consumerArguments
$pythonEnv = Join-Path $root 'build-libdd-c-python'
Run 'python' @('-m', 'venv', $pythonEnv)
$python = Join-Path $pythonEnv 'Scripts/python.exe'
Run $python @('-m', 'pip', 'install', '-r', (Join-Path $root 'src/integration-tests/requirements.txt'))
$previousTestsExe = $env:DD_WIN_PROF_TESTS_EXE
$env:DD_WIN_PROF_TESTS_EXE = Join-Path $build "src/Tests/$Configuration/Tests.exe"
try { Run $python @('-m', 'unittest', 'discover', '-s', (Join-Path $root 'src/integration-tests'), '-p', 'test_*.py', '-v') }
finally { $env:DD_WIN_PROF_TESTS_EXE = $previousTestsExe }
Run $ProfAnalyze @('-expectedJson', (Join-Path $root 'e2e-tests/consumer/expected_profile.json'), '-pprofPath', $capture)
Run $ProfileCheck @('capture', $capture)
Run $ProfAnalyze @('-expectedJson', (Join-Path $root 'e2e-tests/runner-scenarios/scenario_1/expected_profile.json'), '-pprofPath', (Join-Path $capture 'standalone'))
$previousPath = $env:PATH
$env:PATH = (Join-Path $pythonEnv 'Scripts') + ';' + $env:PATH
try {
    Run 'powershell' @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $root 'src/integration-tests/test_rum_scenario.ps1'),
        '-Config', $Configuration, '-Iterations', '3', '-RunnerPath', (Join-Path $build "src/Runner/$Configuration/Runner.exe"))
    Run $pwshPath @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $root 'src/integration-tests/test_ui_hangs.ps1'),
        '-Config', $Configuration, '-UIAppPath', (Join-Path $uiAppOutput 'UIApp.exe'),
        '-OutputRoot', (Join-Path $capture 'ui-hangs'), '-KeepArtifacts')
} finally { $env:PATH = $previousPath }
Write-Host "PASS: Standalone (libdatadog v51.0.0) and exporter-free SDK builds validated separately: libdd-c v0.1.0 tests, native/SDK tests, callback lifecycle/capture, loopback HTTP tests, RUM/UI-hang/restart, consumer isolation, build/link/install/export/import audits. Artifacts: $capture"
Write-Host 'NOT VALIDATED: dd-sdk-cpp dirty checkout install rules, live SDK intake, real standalone intake/backend indexing, integrated memory budget.'
