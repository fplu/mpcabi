#Requires -Version 7.3
# Builds and tests mpcabi with the Windows workflow presets and checks the installed packages. Legs, by default static,
# shared and mt:
#   static, shared  msvc-debug-<leg> and msvc-release-<leg>, both installed into build/install-<leg>, then the package
#                   consumer in Debug and Release, from C++ and from a C-only project, and examples/c_facade on its own
#   mt              msvc-mt (library only, static, CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded), its consumer and the
#                   example the same way, in Release
#   other names     that workflow preset, for example clang-cl-debug, large-limits or msvc-tidy
# Without cl on PATH, it loads the Visual Studio environment first.
param([string[]]$Legs = @('static', 'shared', 'mt'))

# pwsh -File passes "static,mt" as one string.
$Legs = $Legs -split ','
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
Set-Location (Split-Path $PSScriptRoot)
if (-not (Get-Command cl -ErrorAction Ignore)) {
    . "$PSScriptRoot/ci/vs-env.ps1"
}

foreach ($leg in $Legs) {
    if ($leg -notin 'static', 'shared', 'mt') {
        cmake --workflow --preset $leg --fresh
        continue
    }
    # @(...) keeps a single item an array.
    $mt = $leg -eq 'mt'
    $presets = @(if ($mt) { 'msvc-mt' } else { "msvc-debug-$leg"; "msvc-release-$leg" })
    $configs = @(if ($mt) { 'Release' } else { 'Debug'; 'Release' })
    $runtime = @(if ($mt) { '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded' })
    $prefix = "$PWD/build/install-$leg"
    Remove-Item -Recurse -Force $prefix -ErrorAction Ignore
    foreach ($preset in $presets) {
        cmake --workflow --preset $preset --fresh
        cmake --install "build/$preset" --prefix $prefix
    }
    $cache = "build/$($presets[-1])/CMakeCache.txt"
    $version = (Select-String -Path $cache -Pattern '^CMAKE_PROJECT_VERSION:STATIC=(.+)$').Matches[0].Groups[1].Value
    $env:PATH = "$prefix/bin;$env:PATH"
    foreach ($config in $configs) {
        foreach ($mode in 'installed', 'c-only') {
            $build = "build/consumer-$leg-$mode-$config"
            # The C-only project enables no C++.
            $cxx = @(if ($mode -ne 'c-only') { '-DCMAKE_CXX_COMPILER=cl' })
            cmake -S tests/package_consumer -B $build -G Ninja --fresh -DCMAKE_C_COMPILER=cl @cxx `
                "-DCMAKE_BUILD_TYPE=$config" "-DMPCABI_CONSUMER_MODE=$mode" "-DMPCABI_EXPECTED_VERSION=$version" `
                "-DCMAKE_PREFIX_PATH=$prefix" @runtime
            cmake --build $build
            ctest --test-dir $build --output-on-failure
        }
    }
    cmake -S examples/c_facade -B "build/c-facade-$leg" -G Ninja --fresh -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl `
        -DCMAKE_BUILD_TYPE=Release "-DCMAKE_PREFIX_PATH=$prefix" @runtime
    cmake --build "build/c-facade-$leg"
}
"mpcabi Windows legs passed: $($Legs -join ', ')"
