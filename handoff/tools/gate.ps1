# Build and test gate for mpcabi work packages.
#
#   gate.ps1 -Source <tree> -Name <short-name> [-Configs Debug,Release] [-Linux] [-NoTests] [-Extra "-DOPT=VAL ..."]
#
# Windows builds use MSVC (VS 2022) + Ninja; -Linux cross-compiles both fault backends with zig (compile + link only).
# Build directories live under C:\mpb-<name> style short paths to stay below MAX_PATH.
param(
    [Parameter(Mandatory = $true)][string]$Source,
    [Parameter(Mandatory = $true)][string]$Name,
    [string[]]$Configs = @("Debug"),
    [switch]$Linux,
    [switch]$NoTests,
    [string]$Extra = "",
    [int]$TestTimeout = 180
)

$ErrorActionPreference = "Stop"
# "-Configs Debug,Release" arrives as one string with pwsh -File; accept both forms.
$Configs = @($Configs | ForEach-Object { $_ -split "," } | Where-Object { $_ })
$scratch = "C:\Users\PLUMER~1\AppData\Local\Temp\claude\c--Users-Plumerault-Downloads-mpcabi-0-17-2-synchronization-audited-full-r7-mpcabi-0-17-2\09253326-f3d0-4e5a-b033-761c22d97a9c\scratchpad"
$env_cmd = Join-Path $scratch "msvc-env.cmd"
$toolchain = (Join-Path $scratch "linux-xc\toolchain.cmake").Replace('\', '/')
$buildRoot = "C:\Users\Plumerault\Downloads\mpcabi-0.17.2-synchronization-audited-full-r7\mpcabi-0.17.2\build"
$Source = (Resolve-Path $Source).Path
$failed = @()

function Invoke-Step([string]$label, [string]$commandLine) {
    Write-Host ">>> $label"
    & cmd /c "`"$env_cmd`" $commandLine" 2>&1 | Out-String -Width 400 | Tee-Object -Variable output | Out-Null
    $code = $LASTEXITCODE
    if ($code -ne 0) {
        Write-Host ($output -split "`n" | Select-String -Pattern "error|FAILED|warning C|: warning|Failed|\*\*\*" | Select-Object -First 40 | Out-String)
        Write-Host "<<< $label FAILED ($code)"
        return $false
    }
    Write-Host "<<< $label ok"
    return $true
}

foreach ($config in $Configs) {
    $build = Join-Path $buildRoot ("g-" + $Name + "-" + $config.ToLower())
    $configure = "cmake -S `"$Source`" -B `"$build`" -G Ninja -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl -DCMAKE_BUILD_TYPE=$config -DMPCABI_FORCE_GTEST_SHIM=ON -DMPCABI_BUILD_TESTS=ON -DMPCABI_BUILD_EXAMPLES=ON $Extra"
    if (-not (Invoke-Step "configure windows $config" $configure)) { $failed += "configure-$config"; continue }
    if (-not (Invoke-Step "build windows $config" "cmake --build `"$build`"")) { $failed += "build-$config"; continue }
    if (-not $NoTests) {
        Write-Host ">>> ctest windows $config"
        $out = & ctest --test-dir $build --output-on-failure --timeout $TestTimeout 2>&1 | Out-String -Width 400
        if ($LASTEXITCODE -ne 0) {
            Write-Host ($out -split "`n" | Select-Object -Last 80 | Out-String)
            Write-Host "<<< ctest windows $config FAILED"
            $failed += "test-$config"
        } else {
            Write-Host (($out -split "`n" | Select-String -Pattern "tests passed|Total Test time") | Out-String)
            Write-Host "<<< ctest windows $config ok"
        }
    }
}

if ($Linux) {
    foreach ($backend in @("userfaultfd", "signal")) {
        $build = Join-Path $buildRoot ("g-" + $Name + "-linux-" + $backend)
        $configure = "cmake -S `"$Source`" -B `"$build`" -G Ninja `"-DCMAKE_TOOLCHAIN_FILE=$toolchain`" -DCMAKE_BUILD_TYPE=Debug -DMPCABI_FORCE_GTEST_SHIM=ON -DMPCABI_BUILD_TESTS=ON -DMPCABI_BUILD_EXAMPLES=ON -DMPCABI_LINUX_FAULT_BACKEND=$backend $Extra"
        if (-not (Invoke-Step "configure linux $backend" $configure)) { $failed += "configure-linux-$backend"; continue }
        if (-not (Invoke-Step "build linux $backend" "cmake --build `"$build`"")) { $failed += "build-linux-$backend" }
    }
}

if ($failed.Count -gt 0) {
    Write-Host "GATE FAILED: $($failed -join ', ')"
    exit 1
}
Write-Host "GATE PASSED"
exit 0
