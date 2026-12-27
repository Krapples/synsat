<#
.SYNOPSIS
  One-command Windows build for synsat: configure with CMake + Ninja
  under the VS 2026 (version 18) or newer developer environment, build,
  and run CTest.

.DESCRIPTION
  Locates a Visual Studio 2026-or-newer install (install-path pattern
  under "Microsoft Visual Studio\<major>\<edition>", then vswhere as a
  fallback), imports its vcvars64 environment, and uses the VS-bundled
  CMake and Ninja (Ninja may also come from PATH). Fails with a clear
  message when any required tool is missing.

  The build directory is never deleted; configuring in an existing
  directory reconfigures it in place.

.PARAMETER BuildDir
  Build directory. Relative paths are resolved against this script's
  directory (the repo root), not the caller's working directory.
  Default: build

.PARAMETER Config
  Build type passed as -DCMAKE_BUILD_TYPE (Ninja is single-config).
  Default: Release

.PARAMETER Jobs
  Parallelism passed to `cmake --build --parallel`. 0 (the default)
  omits the flag and keeps Ninja's own default parallelism.

.PARAMETER SkipTests
  Configure and build only; do not run CTest.

.PARAMETER NoCfull
  Opt out of the cfull C solver: forwards -DSYNSAT_CFULL=OFF. The C
  solver IS synsat by default: by default (omitted) the CMake default
  SYNSAT_CFULL=ON applies and synsat.exe is the native C implementation.
  -NoCfull alone (without -CppSolver) therefore builds no synsat solver
  executable at all; pass -CppSolver as well for the legacy C++ solver.

.PARAMETER CppSolver
  Build the legacy C++ solver as an opt-in extra: forwards
  -DSYNSAT_CPP_SOLVER=ON. With it, the C++ solver is built as
  synsat_cpp.exe and the C solver as synsat_cfull.exe (instead of
  synsat.exe). By default (omitted) no C++ solver executable is built
  and synsat.exe is the C implementation.

.PARAMETER WithXz
  Enable native .xz input: forwards -DSYNSAT_WITH_XZ=ON (off by default;
  SYNSAT_WITH_XZ stays default OFF in CMake). Requires liblzma at
  configure time, typically via -XzToolchainFile (e.g. vcpkg).

.PARAMETER ClangCl
  Optional path to clang-cl.exe. When given, CMake configures with
  clang-cl for both C and C++ (propagate.c is C17 on MSVC cl and on
  clang-cl alike); MSVC cl stays the default when omitted.

.PARAMETER ClangPgoProfile
  Optional path to a clang PGO profile (.profdata) for an opt-in
  clang-cl -O2 + PGO build (arm C6; requires -ClangCl). The profile is
  copied into the build directory as default.profdata after configure
  and the Release flags become -O2 -fprofile-use -fprofile-correction
  (linker -fprofile-use), matching the measured recipe. Train the
  profile with an instrumented (-fprofile-generate) build of the same
  tree: run representative CNFs twice under
  LLVM_PROFILE_FILE=<dir>/synsat-%p.profraw, then
  llvm-profdata merge -output=<profile> <dir>/*.profraw. The default
  MSVC build is unchanged when this parameter is omitted.

.PARAMETER XzToolchainFile
  Optional CMake toolchain file, forwarded as
  -DCMAKE_TOOLCHAIN_FILE=<file> when given (e.g. vcpkg's
  scripts/buildsystems/vcpkg.cmake). Relative paths are resolved
  against this script's directory (the repo root). The file must
  exist; the script fails fast with a clear message otherwise.
  When the VCPKG_TARGET_TRIPLET environment variable is set, it is
  forwarded as -DVCPKG_TARGET_TRIPLET=<value> (vcpkg.cmake does not
  read the environment variable itself; e.g. x64-windows-static-md
  for a static liblzma with no runtime DLL).

.EXAMPLE
  .\build.ps1
  .\build.ps1 -BuildDir build-release -Jobs 8 -SkipTests
  .\build.ps1 -WithXz -XzToolchainFile <vcpkg>\scripts\buildsystems\vcpkg.cmake
#>
[CmdletBinding()]
param(
  [string]$BuildDir = 'build',
  [string]$Config = 'Release',
  [int]$Jobs = 0,
  [switch]$SkipTests,
  [switch]$NoCfull,
  [switch]$CppSolver,
  [switch]$WithXz,
  [string]$XzToolchainFile = '',
  [string]$ClangCl = '',
  [string]$ClangPgoProfile = ''
)

$ErrorActionPreference = 'Stop'

$repoRoot = if ($PSScriptRoot) { $PSScriptRoot } else { (Get-Location).Path }

if ([string]::IsNullOrWhiteSpace($Config)) {
  throw 'build.ps1: -Config must not be empty (for example: Release).'
}
if ($Jobs -lt 0) {
  throw 'build.ps1: -Jobs must be greater than or equal to 0.'
}

if (-not [string]::IsNullOrWhiteSpace($ClangCl)) {
  if (-not (Test-Path -LiteralPath $ClangCl -PathType Leaf)) {
    throw "build.ps1: -ClangCl not found: $ClangCl (pass the path to clang-cl.exe)."
  }
  $ClangCl = [System.IO.Path]::GetFullPath($ClangCl)
}

if (-not [string]::IsNullOrWhiteSpace($ClangPgoProfile)) {
  if ([string]::IsNullOrWhiteSpace($ClangCl)) {
    throw "build.ps1: -ClangPgoProfile requires -ClangCl (pass the path to clang-cl.exe)."
  }
  if (-not (Test-Path -LiteralPath $ClangPgoProfile -PathType Leaf)) {
    throw "build.ps1: -ClangPgoProfile not found: $ClangPgoProfile (pass the path to a merged .profdata file)."
  }
  $ClangPgoProfile = [System.IO.Path]::GetFullPath($ClangPgoProfile)
}

$xzToolchainFileFull = $null
if (-not [string]::IsNullOrWhiteSpace($XzToolchainFile)) {
  if ([System.IO.Path]::IsPathRooted($XzToolchainFile)) {
    $xzToolchainFileFull = [System.IO.Path]::GetFullPath($XzToolchainFile)
  } else {
    $xzToolchainFileFull = [System.IO.Path]::GetFullPath((Join-Path $repoRoot $XzToolchainFile))
  }
  if (-not (Test-Path -LiteralPath $xzToolchainFileFull -PathType Leaf)) {
    throw ("build.ps1: -XzToolchainFile not found: $xzToolchainFileFull " +
           "(given: $XzToolchainFile). Pass the path to a CMake toolchain file, " +
           'e.g. <vcpkg>\scripts\buildsystems\vcpkg.cmake.')
  }
}

function Test-VsCandidate {
  param([string]$VsInstall)
  if ([string]::IsNullOrWhiteSpace($VsInstall)) { return $false }
  $vcvars64 = Join-Path $VsInstall 'VC\Auxiliary\Build\vcvars64.bat'
  $bundledCmake = Join-Path $VsInstall 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
  return (Test-Path -LiteralPath $vcvars64) -and (Test-Path -LiteralPath $bundledCmake)
}

function Find-VsInstall {
  # A VS developer environment that is already loaded names the install.
  if ($env:VSINSTALLDIR -and (Test-VsCandidate -VsInstall $env:VSINSTALLDIR)) {
    return $env:VSINSTALLDIR
  }

  # Install-path pattern: <ProgramFiles>\Microsoft Visual Studio\<major 18+>\<edition>
  $roots = @()
  if ($env:ProgramFiles) {
    $roots += (Join-Path $env:ProgramFiles 'Microsoft Visual Studio')
  }
  $programFiles = 'C:\Program Files\Microsoft Visual Studio'
  if ($roots -notcontains $programFiles) { $roots += $programFiles }
  foreach ($root in $roots) {
    if (-not (Test-Path -LiteralPath $root)) { continue }
    $versionDirs = Get-ChildItem -LiteralPath $root -Directory |
      Where-Object { $_.Name -match '^\d+$' -and [int]$_.Name -ge 18 } |
      Sort-Object { [int]$_.Name } -Descending
    foreach ($versionDir in $versionDirs) {
      $editions = Get-ChildItem -LiteralPath $versionDir.FullName -Directory |
        Sort-Object Name
      foreach ($edition in $editions) {
        if (Test-VsCandidate -VsInstall $edition.FullName) {
          return $edition.FullName
        }
      }
    }
  }

  # Fallback: vswhere (ships with the VS installer).
  $vswhere = $null
  if ($env:ProgramFiles) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
  }
  if ($vswhere -and (Test-Path -LiteralPath $vswhere)) {
    $install = (& $vswhere -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath |
      Select-Object -First 1)
    if ($install) {
      $install = $install.Trim()
      $major = $null
      if ($install -match 'Microsoft Visual Studio\\(\d+)\\') { $major = [int]$Matches[1] }
      if ($null -eq $major -or $major -ge 18) {
        if (Test-VsCandidate -VsInstall $install) { return $install }
      }
    }
  }
  return $null
}

function Import-VcVars64 {
  param([string]$VsInstall)
  $vcvars64 = Join-Path $VsInstall 'VC\Auxiliary\Build\vcvars64.bat'
  if (-not (Test-Path -LiteralPath $vcvars64)) {
    throw "build.ps1: vcvars64.bat not found under the VS install: $vcvars64"
  }
  $lines = & cmd.exe /c "`"$vcvars64`" >nul && set"
  if ($LASTEXITCODE -ne 0) {
    throw "build.ps1: vcvars64.bat failed with exit code $LASTEXITCODE ($vcvars64)"
  }
  foreach ($line in $lines) {
    if ($line -match '^([^=]+)=(.*)$') {
      Set-Item -Path ("Env:" + $Matches[1]) -Value $Matches[2]
    }
  }
}

function Prepend-ToPath {
  param([string]$Directory)
  if (-not $Directory) { return }
  $parts = @($env:PATH -split ';' | Where-Object { $_ })
  if ($parts -notcontains $Directory) {
    $env:PATH = $Directory + ';' + $env:PATH
  }
}

$vsInstall = Find-VsInstall
if (-not $vsInstall) {
  throw ('build.ps1: no Visual Studio 2026-or-newer install with the C++ ' +
         'toolset and bundled CMake was found (looked under "%ProgramFiles%\Microsoft Visual Studio\<major>=18>\<edition>" ' +
         'and via vswhere). Install Visual Studio 2026 with "Desktop development with C++", then re-run.')
}

$cmakeExe = Join-Path $vsInstall 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
if (-not (Test-Path -LiteralPath $cmakeExe)) {
  throw "build.ps1: VS-bundled CMake not found: $cmakeExe"
}

Import-VcVars64 -VsInstall $vsInstall

$ninjaExe = $null
$bundledNinja = Join-Path $vsInstall 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe'
if (Test-Path -LiteralPath $bundledNinja) {
  $ninjaExe = $bundledNinja
} else {
  $ninjaCommand = Get-Command ninja.exe -ErrorAction SilentlyContinue
  if ($ninjaCommand) { $ninjaExe = $ninjaCommand.Source }
}
if (-not $ninjaExe) {
  throw ('build.ps1: Ninja not found (looked in the VS-bundled CMake directory ' +
         'and on PATH). Install Ninja or use the VS "Desktop development with C++" workload.')
}
Prepend-ToPath -Directory (Split-Path -Parent $ninjaExe)
Prepend-ToPath -Directory (Split-Path -Parent $cmakeExe)

if ([System.IO.Path]::IsPathRooted($BuildDir)) {
  $buildDirFull = [System.IO.Path]::GetFullPath($BuildDir)
} else {
  $buildDirFull = [System.IO.Path]::GetFullPath((Join-Path $repoRoot $BuildDir))
}

Write-Host "build.ps1: VS install : $vsInstall"
Write-Host "build.ps1: CMake       : $cmakeExe"
Write-Host "build.ps1: Ninja       : $ninjaExe"
Write-Host "build.ps1: Build dir   : $buildDirFull"
Write-Host "build.ps1: Config      : $Config"
if ($WithXz) {
  Write-Host 'build.ps1: SYNSAT_WITH_XZ: ON'
}
if ($NoCfull) {
  Write-Host 'build.ps1: SYNSAT_CFULL: OFF (-NoCfull)'
}
if ($CppSolver) {
  Write-Host 'build.ps1: SYNSAT_CPP_SOLVER: ON (-CppSolver)'
}
if ($xzToolchainFileFull) {
  Write-Host "build.ps1: Toolchain   : $xzToolchainFileFull"
}

$configureArgs = @('-S', $repoRoot, '-B', $buildDirFull, '-G', 'Ninja', "-DCMAKE_BUILD_TYPE=$Config")
if ($ClangCl) {
  $configureArgs += "-DCMAKE_C_COMPILER=$ClangCl"
  $configureArgs += "-DCMAKE_CXX_COMPILER=$ClangCl"
  Write-Host "build.ps1: clang-cl    : $ClangCl"
}
if ($ClangPgoProfile) {
  $configureArgs += '-DCMAKE_CXX_FLAGS_RELEASE=-O2 -DNDEBUG -fprofile-use -fprofile-correction'
  $configureArgs += '-DCMAKE_C_FLAGS_RELEASE=-O2 -DNDEBUG -fprofile-use -fprofile-correction'
  $configureArgs += '-DCMAKE_EXE_LINKER_FLAGS_RELEASE=-fprofile-use'
  Write-Host "build.ps1: clang PGO   : $ClangPgoProfile"
}
if ($WithXz) { $configureArgs += '-DSYNSAT_WITH_XZ=ON' }
if ($NoCfull) { $configureArgs += '-DSYNSAT_CFULL=OFF' }
if ($CppSolver) { $configureArgs += '-DSYNSAT_CPP_SOLVER=ON' }
if ($xzToolchainFileFull) { $configureArgs += "-DCMAKE_TOOLCHAIN_FILE=$xzToolchainFileFull" }
# vcpkg.cmake takes the triplet from the cache variable, not the
# environment; forward VCPKG_TARGET_TRIPLET when the caller set it.
if (-not [string]::IsNullOrWhiteSpace($env:VCPKG_TARGET_TRIPLET)) {
  $configureArgs += "-DVCPKG_TARGET_TRIPLET=$env:VCPKG_TARGET_TRIPLET"
  Write-Host "build.ps1: Vcpkg triplet: $env:VCPKG_TARGET_TRIPLET"
}
& $cmakeExe @configureArgs
if ($LASTEXITCODE -ne 0) {
  throw "build.ps1: CMake configure failed with exit code $LASTEXITCODE."
}
if ($ClangPgoProfile) {
  Copy-Item -LiteralPath $ClangPgoProfile -Destination (Join-Path $buildDirFull 'default.profdata') -Force
}

$buildArgs = @('--build', $buildDirFull)
if ($Jobs -gt 0) { $buildArgs += @('--parallel', $Jobs) }
& $cmakeExe @buildArgs
if ($LASTEXITCODE -ne 0) {
  throw "build.ps1: build failed with exit code $LASTEXITCODE."
}

if ($SkipTests) {
  Write-Host 'build.ps1: build succeeded (tests skipped with -SkipTests).'
} else {
  $ctestExe = Join-Path (Split-Path -Parent $cmakeExe) 'ctest.exe'
  if (-not (Test-Path -LiteralPath $ctestExe)) {
    $ctestCommand = Get-Command ctest.exe -ErrorAction SilentlyContinue
    if ($ctestCommand) { $ctestExe = $ctestCommand.Source }
  }
  if (-not $ctestExe -or -not (Test-Path -LiteralPath $ctestExe)) {
    throw 'build.ps1: CTest not found next to the VS-bundled CMake and not on PATH; cannot run tests (use -SkipTests to build without testing).'
  }
  Write-Host 'build.ps1: running CTest...'
  & $ctestExe --test-dir $buildDirFull --output-on-failure
  if ($LASTEXITCODE -ne 0) {
    throw "build.ps1: CTest failed with exit code $LASTEXITCODE."
  }
  Write-Host 'build.ps1: build and tests succeeded.'
}
