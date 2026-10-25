# CMake reference

## Cache options

Set them when you configure mpcabi, such as `-DMPCABI_BUILD_EXAMPLES=OFF`. A default of "top level" is `ON` when mpcabi
is the top-level project and `OFF` below another one.

| Option | Default | Effect |
|---|---|---|
| `BUILD_SHARED_LIBS` | unset | `ON` builds `mpcabi` as a shared library, otherwise a static one |
| `MPCABI_LINUX_FAULT_BACKEND` | `userfaultfd` | the Linux fault backend: `userfaultfd`, which needs `linux/userfaultfd.h`, or `signal`; Windows ignores it |
| `MPCABI_BUILD_TESTS` | top level, unless `BUILD_TESTING` is off | the tests, registered with CTest |
| `MPCABI_BUILD_EXAMPLES` | top level | the examples |
| `MPCABI_BUILD_BENCHMARKS` | `OFF` | `mpcabi_rpc_benchmark` and `mpcabi_wait_word_benchmark` |
| `MPCABI_BUILD_DOCS` | `OFF` | the API reference; needs Doxygen 1.9.8 or later, or `DOXYGEN_EXECUTABLE` set to one |
| `MPCABI_INSTALL` | top level | the install rules, the package files and, at top level, the CPack archives |
| `MPCABI_WARNINGS_AS_ERRORS` | top level | turns the warnings of mpcabi's targets into errors |
| `MPCABI_ENABLE_DEV_TARGETS` | top level | the targets `format`, `check-format`, `check-tidy` and `coverage` |
| `MPCABI_ALLOW_UNTESTED_ARCHITECTURE` | `OFF` | accepts a 64-bit target other than x86-64, with a warning |
| `MPCABI_FORCE_GTEST_SHIM` | `OFF` | the tests use `tests/gtest_shim` instead of GoogleTest, as they do when GoogleTest is not found |
| `MPCABI_REQUIRE_PYTHON_TEST` | `OFF` | a missing uv stops the configure instead of leaving the Python tests out; not with `MPCABI_SANITIZE`, which leaves them out |
| `MPCABI_ENABLE_COVERAGE` | `OFF` | builds mpcabi's targets with `--coverage`; GCC and Clang only |
| `MPCABI_SANITIZE` | empty | the `-fsanitize=` value of every target, such as `address,undefined` or `thread`; GCC and Clang only |
| `MPCABI_UV_EXECUTABLE` | uv on `PATH` or in `~/.local/bin` | the uv that runs the Python tests and `mpcabi_docs_check` |
| `CLANG_FORMAT_EXECUTABLE` | clang-format on `PATH` | the clang-format of `format` and `check-format` |
| `CLANG_TIDY_EXECUTABLE` | `clang-tidy-19` or `clang-tidy` on `PATH` or in Visual Studio's LLVM | the clang-tidy of `check-tidy` |

The limits, `MPCABI_MAX_*` and `MPCABI_POSIX_PRIORITY_INHERITANCE`, are options too ([limits](limits.md)).

## Targets

| Target | What |
|---|---|
| `mpcabi`, alias `mpcabi::mpcabi` | the library |
| `mpcabi::rpc`, `mpcabi::heap`, `mpcabi::os`, `mpcabi::thread` | interface targets that link `mpcabi`, and the components of the package |
| `format`, `check-format`, `check-tidy`, `coverage` | the [development targets](../internals/tooling.md), which start with `mpcabi-` below another project |
| `mpcabi_docs`, `mpcabi_docs_triage` | the API reference, and the list of declarations that have no comment |
| `mpcabi_rpc_benchmark`, `mpcabi_wait_word_benchmark` | the [benchmarks](../../benchmarks/README.md) |
| `mpcabi_minimal_server` and the other `mpcabi_<example>_*` | the [examples](../../examples/README.md) |

A target that links mpcabi gets C++17, the include directories, `Threads::Threads`, `advapi32` on Windows, `rt` where
`shm_open` is not in libc, `MPCABI_LINUX_FAULT_BACKEND_USERFAULTFD` or `MPCABI_LINUX_FAULT_BACKEND_SIGNAL` defined to 1
on Linux, and `/bigobj` with MSVC. At top level, executables and DLLs go to `<build>/bin` unless
`CMAKE_RUNTIME_OUTPUT_DIRECTORY` is set, and `CMAKE_EXPORT_COMPILE_COMMANDS` is on unless you set it.

## Presets

Every configure preset uses Ninja and builds in `build/<preset>` with compile commands and warnings as errors, and all
but `gtest` with the GoogleTest shim. The Linux presets need a Linux host, the Windows ones a Windows host with the x64
tools loaded.

| Configure preset | Builds |
|---|---|
| `{gcc,clang}-{debug,release}-{userfaultfd,signal}` | Linux with GCC 13 or Clang 18 and one fault backend, the Python tests required; `gcc-release-userfaultfd` adds the benchmarks |
| `shared-gcc-debug-userfaultfd`, `shared-clang-release-signal` | the same, shared |
| `pi` | GCC Debug with `MPCABI_POSIX_PRIORITY_INHERITANCE=1` |
| `small-limits` | GCC Debug with every limit at the smallest value that the tests accept |
| `gtest` | GCC Debug with the system GoogleTest |
| `coverage` | GCC Debug with coverage, without the examples |
| `asan-ubsan-userfaultfd`, `asan-ubsan-signal` | Clang Debug with AddressSanitizer and UndefinedBehaviorSanitizer |
| `tsan` | Clang Debug, signal backend, with ThreadSanitizer |
| `minimum-cmake` | GCC Debug, signal backend, for CMake 3.25 |
| `old-glibc` | Debug, signal backend, with the `gcc` and `g++` on `PATH`, for an older distribution |
| `lint-userfaultfd`, `lint-signal` | Clang Debug with the benchmarks, for `check-tidy`; `lint-signal` is shared and also runs `check-format` |
| `library-{static,shared}-{debug,release}` | GCC, the library alone, installed into `build/install-static` or `build/install-shared` |
| `msvc-{debug,release}-{static,shared}` | MSVC, the Python tests required; `msvc-release-static` adds the benchmarks |
| `msvc-mt` | MSVC Release, the library alone, with the static runtime library |
| `msvc-tidy` | MSVC Debug with the benchmarks, for `check-tidy` |
| `clang-cl-debug` | clang-cl Debug |
| `large-limits` | MSVC Debug with large limits |

Each configure preset has a workflow preset of its name, which configures, builds and runs the test preset
`ci-<name>`: the test preset `<name>` with `MPCABI_REQUIRE_FAULT_BACKEND=1` ([testing](../internals/testing.md)). The
library presets and `msvc-mt` stop after the build, and the lint presets and `msvc-tidy` build the targets of the build
presets `check-format`, `check-tidy-userfaultfd`, `check-tidy-signal` and `check-tidy-msvc`. The other build and test
presets have the name of their configure preset; `tsan` leaves out the tests labeled `heap`.

## Package variables and compatibility

`find_package(mpcabi 0.1 CONFIG REQUIRED)` finds an installed mpcabi of the same minor release
([compatibility](compatibility.md#version-numbers)); `COMPONENTS` may name `rpc`, `heap`, `os` and `thread`. The package
finds `Threads` and sets:

| Variable | Value |
|---|---|
| `mpcabi_SHARED` | 1 for a shared mpcabi, 0 for a static one |
| `mpcabi_LINUX_FAULT_BACKEND` | `userfaultfd` or `signal`; empty on Windows |
| `mpcabi_<component>_FOUND` | `TRUE` for each of the four components |

On Linux, `mpcabi.pc` gives pkg-config the include directory and the backend definition in `Cflags`, and the library,
`-pthread` and, where `shm_open` needs it, `-lrt` in `Libs` ([pkg-config](../guides/cmake-integration.md#use-pkg-config)).

## Install layout

| Path | Holds |
|---|---|
| `include/` | every header, `detail/` ones included, and the generated `mpcabi/config_values.hpp` and `mpcabi/export.h` |
| `lib/` | the library, or the import library of `mpcabi.dll` ([file names](c-api.md#linking)) |
| `bin/` | `mpcabi.dll`, and its PDB when the build makes one |
| `lib/cmake/mpcabi/` | `mpcabiConfig.cmake`, `mpcabiConfigVersion.cmake`, `mpcabiTargets*.cmake` |
| `lib/pkgconfig/` | `mpcabi.pc`, on Linux |
| `share/doc/mpcabi/` | `LICENSE`, `README.md`, `CHANGELOG.md`, `SECURITY.md`, `CONTRIBUTING.md`, `docs/` with the Markdown pages, and with `MPCABI_BUILD_DOCS` the API reference in `api/html` |

`lib` is `CMAKE_INSTALL_LIBDIR`, which GNUInstallDirs may set to `lib64`. At top level, `cpack` makes a ZIP of the
install on Windows and a TGZ elsewhere, and `cpack --config CPackSourceConfig.cmake` an archive of the sources.
