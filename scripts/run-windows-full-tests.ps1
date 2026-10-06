param(
    [string]$SourceDir = ".",
    [int]$StressRuns = 20,
    [int]$CTestTimeoutSeconds = 180
)

$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest

function Run([string]$Exe, [string[]]$CommandArgs) {
    Write-Host ""
    Write-Host ">>> $Exe $($CommandArgs -join ' ')" -ForegroundColor Cyan
    & $Exe @CommandArgs
    if ($LASTEXITCODE -ne 0) {
        throw "Command failed with exit code ${LASTEXITCODE}: $Exe $($CommandArgs -join ' ')"
    }
}

$SourceDir = (Resolve-Path $SourceDir).Path
$BuildDir = Join-Path $SourceDir "build\windows-msvc"
$InstallDir = Join-Path $SourceDir "build\windows-install"
$ConsumerSrc = Join-Path $SourceDir "build\windows-consumer-src"
$ConsumerBuild = Join-Path $SourceDir "build\windows-consumer-build"

Write-Host "mpcabi Windows full validation" -ForegroundColor Green
Write-Host "Source:      $SourceDir"
Write-Host "Build:       $BuildDir"
Write-Host "Install:     $InstallDir"
Write-Host "Stress runs: $StressRuns"

Run "cmake" @("--version")

foreach ($p in @($BuildDir, $InstallDir, $ConsumerSrc, $ConsumerBuild)) {
    if (Test-Path $p) {
        Remove-Item -Recurse -Force $p
    }
}

# Configure the Visual Studio multi-config build.
Run "cmake" @(
    "-S", $SourceDir,
    "-B", $BuildDir,
    "-G", "Visual Studio 17 2022",
    "-A", "x64",
    "-DMPCABI_BUILD_TESTS=ON",
    "-DMPCABI_BUILD_EXAMPLES=ON",
    "-DMPCABI_INSTALL=ON",
    "-DMPCABI_FORCE_GTEST_SHIM=ON"
)

# Debug gate.
Run "cmake" @("--build", $BuildDir, "--config", "Debug", "--parallel")
Run "ctest" @(
    "--test-dir", $BuildDir,
    "-C", "Debug",
    "--output-on-failure",
    "--timeout", "$CTestTimeoutSeconds"
)

# Release gate.
Run "cmake" @("--build", $BuildDir, "--config", "Release", "--parallel")
Run "ctest" @(
    "--test-dir", $BuildDir,
    "-C", "Release",
    "--output-on-failure",
    "--timeout", "$CTestTimeoutSeconds"
)

# Repeated Release runs catch timing-sensitive IPC/shutdown bugs.
for ($i = 1; $i -le $StressRuns; ++$i) {
    Write-Host ""
    Write-Host "=== Release stress pass $i / $StressRuns ===" -ForegroundColor Yellow
    Run "ctest" @(
        "--test-dir", $BuildDir,
        "-C", "Release",
        "--output-on-failure",
        "--timeout", "$CTestTimeoutSeconds"
    )
}

# Verify installation.
Run "cmake" @(
    "--install", $BuildDir,
    "--config", "Release",
    "--prefix", $InstallDir
)

# Verify that an independent installed-package consumer can find and link mpcabi.
New-Item -ItemType Directory -Force -Path $ConsumerSrc | Out-Null

@'
cmake_minimum_required(VERSION 3.20)
project(mpcabi_consumer LANGUAGES CXX)

find_package(mpcabi 0.17.2 CONFIG REQUIRED)

add_executable(mpcabi_consumer main.cpp)
target_compile_features(mpcabi_consumer PRIVATE cxx_std_17)
target_link_libraries(mpcabi_consumer PRIVATE mpcabi::rpc mpcabi::heap)
'@ | Set-Content -Encoding UTF8 (Join-Path $ConsumerSrc "CMakeLists.txt")

@'
#include <mpcabi.hpp>

int main()
{
    return 0;
}
'@ | Set-Content -Encoding UTF8 (Join-Path $ConsumerSrc "main.cpp")

Run "cmake" @(
    "-S", $ConsumerSrc,
    "-B", $ConsumerBuild,
    "-G", "Visual Studio 17 2022",
    "-A", "x64",
    "-DCMAKE_PREFIX_PATH=$InstallDir"
)
Run "cmake" @("--build", $ConsumerBuild, "--config", "Release", "--parallel")

$ConsumerExe = Join-Path $ConsumerBuild "Release\mpcabi_consumer.exe"
if (-not (Test-Path $ConsumerExe)) {
    throw "Installed-package consumer executable was not produced: $ConsumerExe"
}

Write-Host ""
Write-Host ">>> $ConsumerExe" -ForegroundColor Cyan
& $ConsumerExe
if ($LASTEXITCODE -ne 0) {
    throw "Installed-package consumer failed with exit code $LASTEXITCODE"
}

Write-Host ""
Write-Host "ALL WINDOWS VALIDATION GATES PASSED" -ForegroundColor Green
Write-Host "Debug suite:        PASS"
Write-Host "Release suite:      PASS"
Write-Host "Release stress:     $StressRuns / $StressRuns PASS"
Write-Host "Install package:    PASS"
Write-Host "External consumer:  PASS"
