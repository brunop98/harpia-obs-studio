<#
.SYNOPSIS
    One-command build for the Harpia recorder on Windows.

.DESCRIPTION
    Configures and builds the Harpia recorder with an installed Visual Studio C++ toolchain.
    The configure step automatically downloads the
    prebuilt dependencies (Qt6 and obs-deps) declared in CMakePresets.json, so no
    manual dependency setup is required.

    Prerequisites (install once):
      * Visual Studio 2022 or 2026 with the "Desktop development with C++" workload
      * CMake >= 3.28 (>= 4.2 for VS 2026) (winget install Kitware.CMake) — then reopen the terminal
      * Git
      * A Windows SDK (the newest complete installed SDK is selected automatically)

.PARAMETER Configuration
    Build configuration. Default: RelWithDebInfo.

.PARAMETER Target
    CMake target to build. Default: harpia-recorder. Pass an empty string or
    "all" to build the whole solution.

.PARAMETER Reconfigure
    Run CMake configure again for the selected build directory.

.PARAMETER WithoutXa1
    Build without the XA1 remote audio integration in build_x64_no_xa1.

.PARAMETER WithoutYtDlp
    Build without yt-dlp video downloads in build_x64_no_ytdlp.
    Use both switches to build in build_x64_no_xa1_no_ytdlp.

.EXAMPLE
    .\harpia\scripts\Build-Harpia.ps1
    Configures (fetching deps on first run) and builds harpia-recorder.

.EXAMPLE
    .\harpia\scripts\Build-Harpia.ps1 -Configuration Release -Reconfigure

.EXAMPLE
    .\harpia\scripts\Build-Harpia.ps1 -WithoutXa1 -Package
#>
[CmdletBinding()]
param(
    [ValidateSet('Debug', 'RelWithDebInfo', 'Release', 'MinSizeRel')]
    [string] $Configuration = 'RelWithDebInfo',
    [string] $Target = 'harpia-recorder',
    [switch] $Reconfigure,
    # Empty = reuse a compatible cached generator, otherwise detect VS 2026/2022.
    [string] $Generator = '',
    [switch] $Run,
    # After building, assemble a self-contained distributable folder
    # (dist/Harpia under the selected build directory) with the exe, runtime DLLs,
    # OBS plugins and data, and the Microsoft Visual C++ runtime.
    [switch] $Package,
    [switch] $WithoutXa1,
    [switch] $WithoutYtDlp
)

$ErrorActionPreference = 'Stop'

if ($Package -and $Configuration -eq 'Debug') {
    throw 'Debug builds require the non-redistributable Visual Studio debug runtime. Share a Release or RelWithDebInfo build instead.'
}

# Repo root is two levels up from this script (harpia/scripts -> repo root).
$RepoRoot = Resolve-Path -Path "$PSScriptRoot/../.."
$buildDirectoryName = 'build_x64'
if ($WithoutXa1) { $buildDirectoryName += '_no_xa1' }
if ($WithoutYtDlp) { $buildDirectoryName += '_no_ytdlp' }
$xa1Mode = if ($WithoutXa1) { 'OFF' } else { 'ON' }
$ytDlpMode = if ($WithoutYtDlp) { 'OFF' } else { 'ON' }
$BuildDir = Join-Path $RepoRoot $buildDirectoryName
. "$PSScriptRoot/WindowsSdk.ps1"

function Assert-Cmake {
    if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
        Write-Host ''
        Write-Host 'ERROR: cmake was not found on your PATH.' -ForegroundColor Red
        Write-Host ''
        Write-Host 'Install it, then open a NEW terminal so PATH refreshes:'
        Write-Host '    winget install Kitware.CMake'
        Write-Host '    https://cmake.org/download/'
        Write-Host ''
        Write-Host 'You also need Visual Studio 2022 or 2026 with the'
        Write-Host '"Desktop development with C++" workload.'
        Write-Host ''
        exit 1
    }
    $versionLines = @(& cmake --version)
    if ($LASTEXITCODE -ne 0 -or $versionLines.Count -eq 0 -or
        $versionLines[0] -notmatch '^cmake version (\d+\.\d+\.\d+)') {
        throw 'Could not determine the installed CMake version. Install CMake from https://cmake.org/download/'
    }
    if ([version]$Matches[1] -lt [version]'3.28.0') {
        throw 'CMake 3.28 or newer is required (4.2 for VS 2026). Download: https://cmake.org/download/'
    }
}

# Intersect installed C++ toolchains with generators supported by this CMake.
function Select-VisualStudioGenerator([string] $Requested, [string] $Cached) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
    if (-not (Test-Path -LiteralPath $vswhere)) {
        throw 'Visual Studio Installer was not found. Install Desktop development with C++: https://visualstudio.microsoft.com/downloads/'
    }
    # Assign the JSON array directly: Windows PowerShell 5.1 otherwise nests it.
    $installs = & $vswhere -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -format json | ConvertFrom-Json
    if ($LASTEXITCODE -ne 0) { throw 'Visual Studio detection failed.' }
    $capabilities = & cmake -E capabilities | ConvertFrom-Json
    if ($LASTEXITCODE -ne 0) { throw 'CMake generator detection failed.' }
    $supported = @($capabilities.generators | ForEach-Object { $_.name })
    $available = @(foreach ($candidate in @(
        @{ Major = 18; Name = 'Visual Studio 18 2026' },
        @{ Major = 17; Name = 'Visual Studio 17 2022' }
    )) {
        $matching = @($installs | Where-Object {
            $_.isComplete -and ([version]$_.installationVersion).Major -eq $candidate.Major
        })
        if ($matching.Count -gt 0 -and $supported -contains $candidate.Name) { $candidate.Name }
    })
    if ($Requested) {
        if ($available -notcontains $Requested) {
            throw "Requested generator '$Requested' requires a complete matching Visual Studio C++ installation and compatible CMake. This Windows project requires a Visual Studio generator."
        }
        return $Requested
    }
    if ($Cached -and $available -contains $Cached) { return $Cached }
    if ($available.Count -gt 0) { return $available[0] }
    throw 'No compatible VS 2022/2026 C++ installation found. Finish Visual Studio setup with Desktop development with C++ and a Windows SDK: https://visualstudio.microsoft.com/downloads/ . VS 2026 requires CMake 4.2 or newer.'
}

Assert-Cmake

$sdkEnvironment = @{}
foreach ($name in @('CMAKE_WINDOWS_KITS_10_DIR', 'WindowsSdkDir', 'WindowsSDKVersion')) {
    $sdkEnvironment[$name] = [Environment]::GetEnvironmentVariable($name)
}
Push-Location $RepoRoot
try {
    $cachePath = Join-Path $BuildDir 'CMakeCache.txt'
    $cacheExists = Test-Path -LiteralPath $cachePath -PathType Leaf
    $cache = Read-HarpiaBuildCache $cachePath
    $cachedGenerator = [string]$cache['CMAKE_GENERATOR']
    $selectedGenerator = Select-VisualStudioGenerator $Generator $cachedGenerator
    Write-Host "==> Using $selectedGenerator (x64)" -ForegroundColor Cyan
    $sdk = Find-HarpiaWindowsSdk
    Write-Host "==> Found Windows SDK $($sdk.Version): $($sdk.Root)" -ForegroundColor Cyan
    # CMake and MSBuild must agree, including SDKs installed outside Program Files
    # and terminals whose developer environment still names an uninstalled SDK.
    $env:CMAKE_WINDOWS_KITS_10_DIR = $sdk.Root
    $env:WindowsSdkDir = $sdk.Root.TrimEnd('\', '/') + [IO.Path]::DirectorySeparatorChar
    $env:WindowsSDKVersion = "$($sdk.Version)\"

    if ($cacheExists -and $cachedGenerator -ne $selectedGenerator) {
        # CMake cannot switch generators in place. Preserve all previous output.
        $resolvedBuild = [IO.Path]::GetFullPath($BuildDir)
        $expectedBuild = [IO.Path]::GetFullPath((Join-Path $RepoRoot $buildDirectoryName))
        if ($resolvedBuild -ne $expectedBuild -or
            ((Get-Item -LiteralPath $BuildDir).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "Refusing to move unexpected build directory: $BuildDir"
        }
        $backup = "$BuildDir.before-generator-change-$(Get-Date -Format 'yyyyMMdd-HHmmss-fff')"
        Move-Item -LiteralPath $resolvedBuild -Destination $backup
        Write-Host "==> Preserved previous build folder: $backup"
        $cacheExists = $false
    }

    $configureFeatures = $cache['ENABLE_HARPIA_XA1'] -ne $xa1Mode -or
        $cache['ENABLE_HARPIA_YTDLP'] -ne $ytDlpMode
    $plan = Get-HarpiaWindowsConfigurePlan -SourceRoot $RepoRoot -BuildDir $BuildDir `
        -Generator $selectedGenerator -Sdk $sdk -Cache $cache -CacheExists $cacheExists `
        -Reconfigure:($Reconfigure -or $configureFeatures)
    if ($plan.Fresh) {
        Write-Host '==> Refreshing the cached SDK/platform selection; existing build output is preserved.' -ForegroundColor Yellow
    }
    if ($plan.Configure) {
        Write-Host '==> Configuring (downloads Qt6/obs-deps on first run)...' -ForegroundColor Cyan
        $cfgArgs = $plan.Arguments + @(
            "-DENABLE_HARPIA_XA1:BOOL=$xa1Mode",
            "-DENABLE_HARPIA_YTDLP:BOOL=$ytDlpMode"
        )
        & cmake @cfgArgs
        if ($LASTEXITCODE -ne 0) { throw "CMake configure failed ($LASTEXITCODE)" }
    }
    else {
        Write-Host "==> Reusing existing configuration in $BuildDir (pass -Reconfigure to redo)." -ForegroundColor DarkGray
    }

    Write-Host "==> Building target '$Target' ($Configuration)..." -ForegroundColor Cyan
    # Build the tree directly (not via the build preset) so we don't depend on the
    # pinned-generator configure preset.
    $buildArgs = @('--build', $BuildDir, '--config', $Configuration, '--parallel')
    if ($Target -and $Target -ne 'all') {
        $buildArgs += @('--target', $Target)
    }
    & cmake @buildArgs
    if ($LASTEXITCODE -ne 0) { throw "CMake build failed ($LASTEXITCODE)" }

    $exe = Join-Path $BuildDir "rundir/$Configuration/bin/64bit/harpia.exe"
    Write-Host ''
    Write-Host '==> Build succeeded.' -ForegroundColor Green
    if (Test-Path $exe) {
        Write-Host "    Run it: $exe"
    }
    else {
        Write-Host "    Look for harpia.exe under: $(Join-Path $BuildDir "rundir/$Configuration/bin/64bit")"
    }
    Write-Host '    (It finds its plugins and data from its own folder, however it is started.)'

    if ($Run) {
        if (-not (Test-Path -LiteralPath $exe)) { throw "Executable not found: $exe" }
        Start-Process -FilePath $exe -WorkingDirectory (Split-Path $exe)
    }

    if ($Package) {
        Write-Host ''
        Write-Host '==> Packaging a self-contained distributable...' -ForegroundColor Cyan

        $runDir = Join-Path $BuildDir "rundir/$Configuration"
        # Validate before replacing the previous distributable. An incomplete
        # targeted build must not become a ZIP that only fails on another PC.
        & "$PSScriptRoot/Test-HarpiaPackage.ps1" -PackageRoot $runDir -Configuration $Configuration

        $dist = Join-Path $BuildDir 'dist/Harpia'
        if (Test-Path $dist) { Remove-Item -Recurse -Force $dist }
        New-Item -ItemType Directory -Force -Path $dist | Out-Null

        # The rundir already has the correct OBS layout: bin/64bit (exe + libobs +
        # Qt/FFmpeg DLLs + the obs-ffmpeg-mux and encoder test helpers + platforms/
        # + the Visual C++ runtime), obs-plugins/64bit, and data/. Copy it wholesale.
        # The Visual C++ runtime is put there by the build itself, from Visual
        # Studio's VC\Redist folder at a version no older than the compiler
        # (harpia/cmake/os-windows.cmake) -- not copied from this PC's System32,
        # which holds whatever version some other program installed.
        Copy-Item -Recurse -Force -Path (Join-Path $runDir '*') -Destination $dist

        & "$PSScriptRoot/Test-HarpiaPackage.ps1" -PackageRoot $dist -Configuration $Configuration

        $expected = @(
            @{ Path = 'bin/64bit/obs-nvenc-test.exe'; Why = 'NVIDIA hardware encoding' },
            @{ Path = 'bin/64bit/obs-amf-test.exe'; Why = 'AMD hardware encoding' },
            @{ Path = 'bin/64bit/obs-qsv-test.exe'; Why = 'Intel hardware encoding (it needs the ATL component to build)' },
            @{ Path = 'bin/64bit/noto-emoji.pack'; Why = 'colour emoji in text clips (they would be one-colour shapes)' }
        )
        foreach ($item in $expected) {
            if (-not (Test-Path -LiteralPath (Join-Path $dist $item.Path))) {
                Write-Host "    WARNING: $($item.Path) is missing: no $($item.Why) in this package." -ForegroundColor Yellow
            }
        }
        Write-Host "==> Distributable ready: $dist" -ForegroundColor Green
        Write-Host "    Contents: bin/64bit (harpia.exe, its DLLs, the Visual C++ runtime, the helpers), obs-plugins/64bit, data/"
        Write-Host "    Zip the '$dist' folder to share it; run bin/64bit/harpia.exe on the other machine."
    }
}
finally {
    foreach ($name in $sdkEnvironment.Keys) {
        [Environment]::SetEnvironmentVariable($name, $sdkEnvironment[$name])
    }
    Pop-Location
}
