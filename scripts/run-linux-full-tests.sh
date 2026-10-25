#!/usr/bin/env bash
# Builds and tests mpcabi with the Linux workflow presets and checks the installed packages; run it as a normal user.
# The arguments name the legs, by default all but old-glibc:
#   <preset>       that workflow preset; after gcc-release-* the rpc tests run again with a 1 MiB stack
#   tsan           that preset without address space randomization: LLVM 18's TSan handles at most 30 bits of it
#   minimum-cmake  that preset with CMake 3.25 from uvx
#   library        library-{static,shared}-{debug,release} installed into build/install-{static,shared}, then the
#                  package consumer against each prefix in Debug and Release through find_package and pkg-config, and
#                  from a C-only project against the shared one (a static C++ library needs a C++ link), and
#                  examples/c_facade on its own against each; last, the CPack TGZ of library-static-release in
#                  build/package
#   subproject     the package consumer with mpcabi added through FetchContent
# Heap and multiprocess tests with vm.unprivileged_userfaultfd=1 run separately: scripts/ci/uffd-rerun.sh.
set -euo pipefail
cd "$(dirname "$0")/.."

legs=("$@")
if [ ${#legs[@]} -eq 0 ]; then
    legs=(gcc-debug-userfaultfd gcc-debug-signal gcc-release-userfaultfd gcc-release-signal clang-debug-userfaultfd
        clang-debug-signal clang-release-userfaultfd clang-release-signal shared-gcc-debug-userfaultfd
        shared-clang-release-signal pi small-limits gtest coverage asan-ubsan-userfaultfd asan-ubsan-signal tsan
        minimum-cmake library subproject)
fi

consumer() { # <build dir> <mode> <config> [cmake options]
    cmake -S tests/package_consumer -B "$1" -G Ninja --fresh -DMPCABI_CONSUMER_MODE="$2" -DCMAKE_BUILD_TYPE="$3" \
        "${@:4}"
    cmake --build "$1"
    ctest --test-dir "$1" --output-on-failure
}

for leg in "${legs[@]}"; do
    case $leg in
    tsan)
        setarch "$(uname -m)" -R cmake --workflow --preset tsan --fresh
        ;;
    minimum-cmake)
        uvx --from 'cmake==3.25.*' cmake --workflow --preset minimum-cmake --fresh
        ;;
    library)
        for linkage in static shared; do
            prefix=$PWD/build/install-$linkage
            rm -rf "$prefix"
            for config in debug release; do
                cmake --workflow --preset "library-$linkage-$config" --fresh
                cmake --install "build/library-$linkage-$config"
            done
            version=$(sed -n 's/^CMAKE_PROJECT_VERSION:STATIC=//p' "build/library-$linkage-release/CMakeCache.txt")
            modes=(installed pkg-config)
            if [ $linkage = shared ]; then
                modes+=(c-only)
            fi
            for config in Debug Release; do
                for mode in "${modes[@]}"; do
                    PKG_CONFIG_PATH=$prefix/lib/pkgconfig consumer "build/consumer-$linkage-$mode-$config" "$mode" \
                        "$config" -DMPCABI_EXPECTED_VERSION="$version" -DCMAKE_PREFIX_PATH="$prefix"
                done
            done
            cmake -S examples/c_facade -B "build/c-facade-$linkage" -G Ninja --fresh -DCMAKE_BUILD_TYPE=Release \
                -DCMAKE_PREFIX_PATH="$prefix"
            cmake --build "build/c-facade-$linkage"
        done
        cpack -G TGZ --config build/library-static-release/CPackConfig.cmake -B build/package
        ;;
    subproject)
        consumer build/consumer-subproject subproject Debug
        ;;
    *)
        cmake --workflow --preset "$leg" --fresh
        if [[ $leg == gcc-release-* ]]; then
            (ulimit -s 1024 && ctest --preset "ci-$leg" -R '^mpcabi_rpc_tests$')
        fi
        ;;
    esac
done
echo "mpcabi Linux legs passed: ${legs[*]}"
