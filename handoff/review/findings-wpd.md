## [build must] Default build fails to compile three test suites when GoogleTest is installed (tests/CMakeLists.txt)

Problem: MPCABI_FORCE_GTEST_SHIM defaults to OFF (CMakeLists.txt:17). tests/CMakeLists.txt:10-22 then calls find_package(GTest QUIET) and, when it succeeds, links mpcabi_gtest_no_main to the real GTest::gtest. The three custom mains call the shim-only function testing::RunAllTests() (tests/test_multiprocess.cpp:309, tests/test_readme_example.cpp:119, tests/test_vector_math_example.cpp:221), which does not exist in GoogleTest. These are the only shim-only API uses (grep). Scenario: on Ubuntu with libgtest-dev, or with a vcpkg/Conan toolchain that provides GTest, `cmake -S . -B b && cmake --build b` (tests default ON at top level) fails with "'RunAllTests' is not a member of 'testing'". docs/testing.md:42 calls the shim 'GoogleTest-compatible', and its backend-matrix commands (docs/testing.md:67,71) do not pass the shim flag. Every preset, every CI job and the Windows script force the shim ON, so this default path has never been built. There is also a behaviour difference: the shim's EXPECT_* throw and end the test, while GoogleTest's EXPECT_* continue.

Proposal: Make the custom mains framework-neutral. Add InitGoogleTest(int*, char**) and a RUN_ALL_TESTS() macro to tests/gtest_shim/gtest/gtest.h. In the three mains, call ::testing::InitGoogleTest(&argc, argv) before reading the peer paths and end with `return RUN_ALL_TESTS();`. The alternative is to drop find_package(GTest) and always use the shim, and stop calling it GoogleTest-compatible. Add a CI leg that installs libgtest-dev and configures with -DMPCABI_FORCE_GTEST_SHIM=OFF. Also default MPCABI_BUILD_TESTS to BUILD_TESTING when that variable is defined, so packagers who turn tests off the standard way never compile them.

## [build must] Vendored builds create global quality targets that collide with the parent project, plus other side effects (CMakeLists.txt)

Problem: The quality tooling is set up unconditionally, including under add_subdirectory/FetchContent. It creates custom targets with global, unprefixed names: format and check-format (CMakeLists.txt:169-184), check-tidy (209-218) and coverage (188-192). The always-failing fallback targets for a missing tool use the same names. Target names are global (CMP0002), so a parent that already defines format, check-format or coverage (common) fails at configure with 'add_custom_target cannot create target "format" because another target with the same name already exists', in either include order. The same block also:
- writes mpcabi_format_files.txt and mpcabi_tidy_files.txt into the parent's top-level ${CMAKE_BINARY_DIR} (165-166, 205-206);
- adds two CONFIGURE_DEPENDS GLOB_RECURSE checks that re-run on every parent build;
- forces set(CMAKE_EXPORT_COMPILE_COMMANDS ON) (line 25), which overrides a parent's -DCMAKE_EXPORT_COMPILE_COMMANDS=OFF for mpcabi targets and can produce a partial compile_commands.json;
- makes the coverage target run the parent's whole ctest from ${CMAKE_BINARY_DIR}.
Related: the README vendoring snippet sets MPCABI_INSTALL OFF. A parent that installs and exports a static library linking mpcabi::heap then fails install(EXPORT) with 'requires target "mpcabi_heap" that is not in any export set'.

Proposal: Guard lines 153-219 and line 25 with an option such as option(MPCABI_ENABLE_DEV_TARGETS ... ${MPCABI_DEFAULT_TOP_LEVEL_ON}), or with PROJECT_IS_TOP_LEVEL. Prefix the targets: mpcabi-format, mpcabi-check-format, mpcabi-check-tidy, mpcabi-coverage. Write the file lists to ${PROJECT_BINARY_DIR}. Set CMAKE_EXPORT_COMPILE_COMMANDS only when top-level and not already defined, or move it into the presets. Document that parents exporting static libraries must keep MPCABI_INSTALL ON. Add a CI job that consumes mpcabi through add_subdirectory from a parent that defines its own format target and an exported static library.

## [build must] The userfaultfd CI job probably exercises none of the default Linux backend and still passes (.github/workflows/ci.yml)

Problem: userfaultfd is the documented Linux default (CMakeLists.txt:5, README.md:153). The library calls the userfaultfd syscall without UFFD_USER_MODE_ONLY (src/os/linux/fault_mapping_userfaultfd.cpp:39,55). Since Linux 5.11 the default is vm.unprivileged_userfaultfd=0, so that call returns EPERM for any process without CAP_SYS_PTRACE. GitHub-hosted runners run steps as the unprivileged 'runner' user, and Docker's default seccomp profile also blocks the syscall. When the backend is unavailable, the raw-pointer tests just `return;` (tests/test_heap.cpp:38-49 and 127-134, test_multiprocess.cpp:264, test_readme_example.cpp:96, test_vector_math_example.cpp:134,199), and the shim prints '[  PASSED  ]' (tests/gtest_shim/gtest/gtest.h:53). Skipping is documented (docs/testing.md, docs/fault-backends.md), but it means job linux-userfaultfd-build (ci.yml:44-51) is green whether or not any userfaultfd code ran, and nothing in the log tells the two apart. It is also the only leg on this backend (GCC Release); the Debug, Clang, sanitizer and install legs all use signal (ci.yml:16,62). Users hit the same problem: ServerHeap throws when the guard is not installed (src/heap/shared_heap.cpp:119), so the README's remote vector_math example fails on a stock Ubuntu host. Confidence: the kernel behaviour is certain; the runner's sysctl value is very likely but was not observed here.

Proposal: In each userfaultfd leg, add a step `sudo sysctl -w vm.unprivileged_userfaultfd=1 && sysctl vm.unprivileged_userfaultfd`. Make skips visible and enforceable: the test binaries return a dedicated exit code when the backend is unavailable and CTest maps it with SKIP_RETURN_CODE; an environment switch (for example MPCABI_REQUIRE_FAULT_BACKEND=1, set in CI) turns a skip into a failure. Run the userfaultfd backend in the Debug, Clang and ASan legs as well. Document the sysctl / CAP_SYS_PTRACE / seccomp requirement in the README quick start. A separate, library-side option is to retry with UFFD_USER_MODE_ONLY; that changes C++ code and kernel-fault semantics, so treat it on its own.

## [build must] check-tidy cannot pass on any platform or generator (cmake/CheckTidy.cmake)

Problem: The tidy list is a raw glob of every source and header (CMakeLists.txt:195-206), not the translation units of the current build:
- On Windows it includes src/os/posix/*, src/os/linux/fault_mapping_userfaultfd.cpp, src/thread/posix/* and examples/readme/process_setup_posix.cpp. build/claude-tidy/mpcabi_tidy_files.txt has 100 entries; that build's compile_commands.json has 43.
- On Linux the list includes 10 Windows sources.
Those files get interpolated flags and fail with clang-diagnostic-error. With MSVC compile commands every translation unit also fails: `clang-tidy src/os/error.cpp -p build/claude-tidy` reports "argument unused during compilation: '/Zc:preprocessor' [clang-diagnostic-unused-command-line-argument]", which WarningsAsErrors '*' turns into an error.
Other problems:
- The Visual Studio generator used in the README produces no compile_commands.json (none exists in build/windows-msvc), yet the target is still created.
- CheckTidy.cmake stops at the first failing file, so each run reports one file.
- The tidy version is not pinned. LLVM 18.1.8 on this machine cannot parse the MSVC STL: the VS 2022 14.44 headers reject Clang < 19 with STL1000, and outside a Developer prompt clang picks up VS 2026's 14.51 headers ('__builtin_verbose_trap' undeclared). Every translation unit fails before any project code is analysed.
Beyond the infrastructure, about 14 files have real diagnostics on Windows.

Proposal: Build the list from the actual build: in CheckTidy.cmake, read ${MPCABI_BUILD_DIR}/compile_commands.json with string(JSON) and lint only entries under src/, tests/ and examples/, excluding tests/gtest_shim/. Cover headers through a HeaderFilterRegex limited to the project (for example '.*/(include|src|tests|examples)/.*') instead of passing .hpp files directly. For MSVC and clang-cl, pass --extra-arg=-Wno-unused-command-line-argument (or fix the flag, see the MSVC flags item). For generators without compile-commands support, fail at configure with a clear message or do not create the target. Check `clang-tidy --version`: at least 19 for VS 2022 17.14, at least 20 for VS 2026. Collect all failures and run in parallel (run-clang-tidy -p). Then fix the ~14 files with real diagnostics. That last step changes library code; the CMake changes alone do not.

## [build should] check-format fails on 44 of 106 files and the clang-format version is not pinned (cmake/CheckFormat.cmake)

Problem: I re-ran `clang-format --dry-run --Werror` (18.1.8) over the generated list build/claude-baseline/mpcabi_format_files.txt. 44 of 106 files fail: 10 in include/mpcabi, 17 in src, 11 in tests and 6 in examples. These are real deviations, not version quirks. Examples: unsorted includes (<string_view> before <stdexcept>) and a trailing blank line in tests/support/process_windows.cpp:4-5 and :84; argument packing at src/os/posix/shared_memory.cpp:194. The README's 'Quality targets' section advertises the target, but CI never runs it. find_program(NAMES clang-format) (CMakeLists.txt:167) accepts any major version, and different majors format differently. CheckFormat.cmake suppresses clang-format output (OUTPUT_QUIET/ERROR_QUIET) and prints only file names, so contributors cannot see what is wrong.

Proposal: Pin one clang-format version, for example 18.1.8. It is available as a PyPI wheel, so `uvx --from clang-format==18.1.8 clang-format` works with the existing uv setup and needs no LLVM or conda install. In CheckFormat.cmake, check the version from `--version` and fail with FATAL_ERROR on a mismatch; let CLANG_FORMAT_EXECUTABLE be overridden. Run the format target once with the pinned version and commit the whitespace-only result: it touches include/ and src/ but changes no semantics. On failure, print clang-format's --dry-run diagnostics instead of only file names.

## [build should] CI does not run the format or tidy gates (.github/workflows/ci.yml)

Problem: ci.yml contains only build and test jobs: linux, linux-userfaultfd-build, sanitizers and windows. docs/quality.md:3 states that 'The project does not require CI to use them'. As a result check-format and check-tidy have drifted into the broken state described in the two items above, and any cleanup will regress again without an enforcing job.

Proposal: Add a lint job on a pinned ubuntu-24.04 runner:
- Install uv with astral-sh/setup-uv pinned by SHA.
- Run check-format with the pinned clang-format: point -DCLANG_FORMAT_EXECUTABLE at the uvx-provided binary, or run `uvx --from clang-format==18.1.8 clang-format --dry-run --Werror` over `git ls-files '*.cpp' '*.hpp' '*.h'`.
- Configure Ninja once per Linux backend (signal and userfaultfd) and run the fixed check-tidy with a pinned clang-tidy (apt clang-tidy-19, or uvx clang-tidy==19.*).
Optionally add a Windows tidy job inside a vcvars environment, after the MSVC flag fix. Make these jobs required status checks.

## [build should] `cmake --preset coverage` fails at generate time because tests depend on example targets (tests/CMakeLists.txt)

Problem: tests/CMakeLists.txt:117-132 links mpcabi_vector_math_remote_client and mpcabi_vector_math_engine, and passes $<TARGET_FILE:...> of mpcabi_vector_math_local_example, mpcabi_vector_math_remote_client_example and mpcabi_vector_math_remote_server to add_test. These targets exist only in examples/vector_math/CMakeLists.txt, which is added only when MPCABI_BUILD_EXAMPLES is ON (CMakeLists.txt:221-224). Any configuration with MPCABI_BUILD_TESTS=ON and MPCABI_BUILD_EXAMPLES=OFF therefore fails at generation with 'Error evaluating generator expression $<TARGET_FILE:mpcabi_vector_math_local_example> ... No target'. That includes the shipped coverage preset (CMakePresets.json:84-96, BUILD_EXAMPLES OFF), which docs/quality.md:54 tells users to run. No CI job uses presets or EXAMPLES=OFF, so nobody noticed. Separately, examples/readme/peer.cpp is compiled twice: once by examples/readme and once in tests/CMakeLists.txt:70-80.

Proposal: Make the tests independent of the examples switch. One way: when the targets are missing, add the example from tests, e.g. `if(NOT TARGET mpcabi_vector_math_engine) add_subdirectory(${PROJECT_SOURCE_DIR}/examples/vector_math ${PROJECT_BINARY_DIR}/examples/vector_math EXCLUDE_FROM_ALL) endif()`. The other: wrap the vector_math test in `if(TARGET mpcabi_vector_math_remote_server)` and print a status message when it is skipped. Reuse mpcabi_readme_peer_example instead of rebuilding peer.cpp. Add a CI leg that runs the coverage preset, or any EXAMPLES=OFF configuration.

## [build should] Labels of mpcabi_negative_tests are mangled, so `ctest -L heap` and `-L c-abi` skip them (tests/CMakeLists.txt)

Problem: mpcabi_add_library_test passes `LABELS ${label}` unquoted (tests/CMakeLists.txt:32). For the call with "rpc;heap;c-abi" (line 67) the list expands into separate arguments: LABELS becomes only 'rpc', and a bogus test property 'heap' is set to 'c-abi'. The generated build/claude-baseline/tests/CTestTestfile.cmake shows `set_tests_properties("mpcabi_negative_tests" PROPERTIES LABELS "rpc" heap "c-abi" ...)`. The per-layer commands in docs/testing.md:29-30 (ctest -L heap / -L c-abi) therefore never run the boundary-misuse regression tests, although the table in docs/testing.md lists them under those labels.

Proposal: Quote the value: `set_tests_properties(${target} PROPERTIES LABELS "${label}")`. Optionally assert in CI, for example with `ctest -N -L heap`, that each documented label selects the expected executables.

## [build should] Unit test suites have no timeout outside CI, contrary to the documented deadlock policy (tests/CMakeLists.txt)

Problem: Only the readme, vector_math and multiprocess tests get TIMEOUT 60 (tests/CMakeLists.txt:98,133,156). mpcabi_add_library_test (lines 25-33) sets no timeout for the os, thread, rpc, heap, c-abi and negative suites, although test_thread.cpp and test_rpc.cpp start std::thread 9 and 13 times. The project calls enable_testing() rather than include(CTest), so there is no DART_TESTING_TIMEOUT default, and the test presets (CMakePresets.json:128-178) set no execution.timeout. A deadlock regression therefore hangs `ctest --preset dev`, the README's `ctest --test-dir build/linux --output-on-failure`, and the coverage target indefinitely; only the CI commands pass --timeout. This contradicts CONTRIBUTING.md:15 ('must remain externally bounded by CTest timeouts') and docs/testing.md:86 ('a deadlock is a test failure, not an unbounded CI wait').

Proposal: Set TIMEOUT 120 (or a per-label value) inside mpcabi_add_library_test. Add "execution": {"timeout": 180} to a hidden base test preset that all test presets inherit. Pass --timeout to ctest in the coverage custom target.

## [build should] -Werror and /WX are forced on everyone who builds the libraries, with no opt-out (CMakeLists.txt)

Problem: mpcabi_apply_warnings (CMakeLists.txt:81-106) adds -Werror or /WX PRIVATE to mpcabi_os, mpcabi_thread and mpcabi_heap in every configuration: vendored, FetchContent, distro and vcpkg/Conan builds. docs/quality.md:45-46 states deliberately that there is no option to disable it. Each new GCC, Clang or MSVC release adds warnings to -Wall/-Wextra or /W4 (GCC 13's -Wdangling-reference, for example). Packagers inject their own flags (_FORTIFY_SOURCE, -O3, hardening flags). GCC builds of this tree have not been verified: Linux was only cross-compiled with clang 21. A single new warning becomes a hard build failure in the consumer's tree, which the consumer cannot switch off without patching mpcabi.

Proposal: Keep the warning set but make the error behaviour configurable: option(MPCABI_WARNINGS_AS_ERRORS ... ${MPCABI_DEFAULT_TOP_LEVEL_ON}), adding -Werror or /WX only when it is ON. Better still, drop those two flags and set CMAKE_COMPILE_WARNING_AS_ERROR=ON in presets and CI (CMake 3.24 or later; users can override with --compile-no-warning-as-error). Update docs/quality.md to match.

## [build should] SameMajorVersion package policy makes every 0.x release 'compatible' (CMakeLists.txt)

Problem: write_basic_package_version_file uses COMPATIBILITY SameMajorVersion (CMakeLists.txt:253-256). The generated build/claude-baseline/mpcabiConfigVersion.cmake compares only the major version '0'. So find_package(mpcabi 0.16 CONFIG REQUIRED) accepts 0.17.2, and a project that asks for 0.17 will silently accept a future 0.18 or 0.99. Under 0.x semver, minor releases are breaking, and this project treats wire and layout compatibility as strict (SECURITY.md:27; ProtocolVersion at include/mpcabi/rpc/limits.hpp:75; HeapLayoutVersion at src/heap/shared_heap.cpp:46). Peers built from different minors can then fail the handshake at runtime instead of failing at configure. Two smaller problems in cmake/mpcabiConfig.cmake.in: it calls check_required_components(mpcabi) but never sets mpcabi_<comp>_FOUND, so find_package(mpcabi REQUIRED COMPONENTS heap) fails; and the configured fault backend is not exposed to consumers.

Proposal: Use COMPATIBILITY SameMinorVersion while the major version is 0, and switch to SameMajorVersion at 1.0. In mpcabiConfig.cmake.in, set mpcabi_os_FOUND, mpcabi_thread_FOUND, mpcabi_rpc_FOUND and mpcabi_heap_FOUND to TRUE before check_required_components. Export the backend as a variable: set(mpcabi_LINUX_FAULT_BACKEND @MPCABI_LINUX_FAULT_BACKEND@).

## [build should] CMakePresets.json needs CMake 3.25, works only with make, and has no Windows preset (CMakePresets.json)

Problem: Schema version 6 (CMakePresets.json:2) requires CMake 3.25 or later, while cmake_minimum_required is 3.20. Users on 3.20-3.24 can build from the command line, but `cmake --preset` errors out, and nothing in the file needs v6. All seven presets hard-code the 'Unix Makefiles' generator with no hostSystemName condition, so `cmake --preset dev` (docs/quality.md:8) fails on Windows without make. There is no MSVC or Visual Studio preset: the Windows configuration exists only inside scripts/run-windows-full-tests.ps1, which hard-codes 'Visual Studio 17 2022' (line 43) and so fails on machines that only have VS 2026. The asan-ubsan preset puts GCC/Clang-only flags in CMAKE_CXX_FLAGS. Without inheritance, every preset repeats the same cache variables. CI uses none of the presets, which is how the coverage preset broke unnoticed.

Proposal: Either lower the schema to version 3 (CMake 3.21, generator optional), or raise cmake_minimum_required to 3.25 and add workflow presets. Add a hidden base preset (cache variables, binaryDir, Ninja) and inherit from it. Use condition blocks so userfaultfd, signal, asan, tsan and coverage are Linux-only. Add windows-msvc-debug and windows-msvc-release presets (VS 17 2022 x64, or Ninja with the msvc toolset), and test presets with execution.timeout. Have CI and the PowerShell script call the presets, e.g. `cmake --workflow --preset ...`.

## [build should] Unsupported platforms fail late in compilation, or are not rejected at all (CMakeLists.txt)

Problem: Every non-WIN32 system takes the Linux branch, and MPCABI_LINUX_FAULT_BACKEND defaults to userfaultfd (CMakeLists.txt:5, 39-48, 137-146). On macOS, FreeBSD or Cygwin, configure succeeds and the build then stops with "fatal error: 'linux/userfaultfd.h' file not found" (src/os/linux/fault_mapping_userfaultfd.cpp:13). With -DMPCABI_LINUX_FAULT_BACKEND=signal those platforms compile a path nobody has tested, and MinGW goes through the GCC-flag branch, also untested. Further gaps:
- nothing checks CMAKE_SIZEOF_VOID_P, so 32-bit builds are attempted but never tested;
- there is no configure-time check that linux/userfaultfd.h exists (musl or minimal sysroots);
- no document states minimum OS versions. Windows needs VirtualAlloc2 and MapViewOfFile3 (Windows 10 1803 / Server 2019); they are looked up at runtime (src/os/windows/virtual_memory.cpp:25, shared_memory.cpp:135), so older hosts fail only at first use.

Proposal: Add configure-time checks:
- `if(NOT WIN32 AND NOT CMAKE_SYSTEM_NAME STREQUAL Linux) message(FATAL_ERROR ...)`;
- reject MINGW and CYGWIN until they are supported;
- `if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)` FATAL_ERROR until 32-bit is tested;
- check_include_file_cxx(linux/userfaultfd.h ...) with an error message that suggests the signal backend.
Publish a supported-platform table: Windows 10 1803+ / Server 2019+ x64; Linux kernel and glibc minimums; x86-64 only unless ARM64 is tested; the tested compiler versions.

## [build should] Linking fails on glibc older than 2.34 because librt is never linked (CMakeLists.txt)

Problem: shm_open and shm_unlink are used in src/os/posix/shared_memory.cpp:72, 81, 90, 97, 115, 190 and 214, and in tests/support/shared_memory_cleanup_posix.cpp:60. Before glibc 2.34 these functions live in librt. mpcabi_os links only Threads::Threads (CMakeLists.txt:41), and -pthread does not pull in librt. On RHEL/Rocky 8 (glibc 2.28), Ubuntu 20.04 or Debian 11 (2.31) and Amazon Linux 2, linking any test, example or consumer executable fails with "undefined reference to `shm_open'". CI runs only on ubuntu-latest (glibc 2.39), so the failure never shows there.

Proposal: include(CheckSymbolExists) and run check_symbol_exists(shm_open sys/mman.h MPCABI_SHM_OPEN_IN_LIBC). If that fails, retry with CMAKE_REQUIRED_LIBRARIES=rt and add target_link_libraries(mpcabi_os PUBLIC rt). Use the plain name 'rt' so the exported targets stay relocatable. Alternatively, declare glibc 2.34 as the minimum and fail at configure. Add an old-glibc container leg to CI (rockylinux:8 or ubuntu:20.04).

## [build should] MSVC flag branch breaks clang-cl and depends on CMake's implicit /EHsc (CMakeLists.txt)

Problem: `if(MSVC)` is also true for clang-cl, so mpcabi_apply_warnings (CMakeLists.txt:82-90) passes /Zc:preprocessor, which clang-cl ignores; combined with /WX this becomes a hard error. Reproduced with clang-cl 18.1.8 on a scratch file: `clang-cl /W4 /WX /Zc:preprocessor ...` fails with "argument unused during compilation: '/Zc:preprocessor' [-Werror,-Wunused-command-line-argument]" (exit 1), and succeeds without that flag. Every translation unit therefore fails with `-T ClangCL` or Ninja plus clang-cl; this is the same error that breaks check-tidy. Separately, the library throws and catches C++ exceptions but never requests /EHsc. It works only because CMake's default CMAKE_CXX_FLAGS contains it (build/claude-baseline/CMakeCache.txt: '/DWIN32 /D_WINDOWS /EHsc'). A toolchain file or parent project that sets CMAKE_CXX_FLAGS without /EHsc gets warning C4530, which /W4 /WX turns into error C2220.

Proposal: Emit /Zc:preprocessor only for real MSVC: $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:MSVC>>:/Zc:preprocessor> (clang-cl reports CXX_COMPILER_ID Clang). Add $<$<COMPILE_LANGUAGE:CXX>:/EHsc> explicitly in the MSVC branch; both compilers accept it. Add a Windows clang-cl leg to CI (-T ClangCL).

## [build should] Windows package cannot hold Debug and Release, and Debug consumers get CRT mismatches (CMakeLists.txt)

Problem: The static libraries have no DEBUG_POSTFIX (CMakeLists.txt:27, 52, 125, 232-237). Installing --config Debug and --config Release into one prefix writes the same lib/mpcabi_os.lib, mpcabi_thread.lib and mpcabi_heap.lib twice, while mpcabiTargets-debug.cmake and mpcabiTargets-release.cmake point at the same files. The publication gate installs only Release (scripts/run-windows-full-tests.ps1:82-86). A Debug consumer (CMake maps it to the only available configuration) or a /MT consumer then fails with LNK2038 (_ITERATOR_DEBUG_LEVEL or RuntimeLibrary mismatch) as soon as it references any mpcabi symbol. The gate never sees this: its consumer is Release-only and references no symbol. The compiler PDBs of the /Zi static libraries are not installed either, so Debug consumers get LNK4099 once the build tree is gone.

Proposal: Set DEBUG_POSTFIX d on the three libraries, or CMAKE_DEBUG_POSTFIX at top level. Install both configurations in the script and in CI, and build the consumer in both Debug and Release. For debug info, either embed it (CMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded, policy CMP0141, CMake 3.25) or set COMPILE_PDB_NAME and install the PDBs. Document that the package uses the /MD[d] CRT, or honour CMAKE_MSVC_RUNTIME_LIBRARY (or a dedicated option) for /MT.

## [build should] Installed-package consumer gate checks only include paths and runs only on Windows (scripts/run-windows-full-tests.ps1)

Problem: The generated consumer (scripts/run-windows-full-tests.ps1:91-109) does `#include <mpcabi.hpp>` and returns 0. It references no symbol, so the linker pulls no object from the static libraries, and the exported link interface is never exercised: Threads::Threads, library order, CRT flavour, and a future rt dependency. The script hard-codes `find_package(mpcabi 0.17.2 ...)` (line 95), which will drift with the next release. On Linux, CI runs `cmake --install` (ci.yml:41-42) but never builds a consumer against the result. Nothing tests consumption through add_subdirectory or FetchContent, the README's vendoring snippet, or including <windows.h> before mpcabi headers.

Proposal: Check in tests/package_consumer/: its own project(), find_package(mpcabi ${MPCABI_EXPECTED_VERSION} CONFIG REQUIRED), and a switch for add_subdirectory mode. main.cpp should:
- call mpcabi_clear_last_error() and mpcabi_last_error_code();
- call mpcabi_heap_create(nullptr, 0, 0, 0, &h) and expect mpcabi_heap_status_invalid_argument;
- instantiate mpcabi::Rpc::FunctionCollection.
Add a second translation unit that includes <windows.h> before <mpcabi.hpp>. Build it in Linux and Windows CI, in Debug and Release, both against the install prefix and via add_subdirectory. Pass the version from the build (PROJECT_VERSION) instead of a literal.

## [build should] Public headers fail to compile after <windows.h> without NOMINMAX (include/mpcabi/rpc/stack.hpp)

Problem: Two public headers call std::numeric_limits<std::size_t>::max() unparenthesised: include/mpcabi/rpc/stack.hpp:668 (reached from <mpcabi/rpc.hpp>) and include/mpcabi/heap/allocator.hpp:49 (reached from <mpcabi/heap.hpp>). Windows code commonly includes <windows.h> first, and then the windows.h max() macro breaks these lines. Reproduced with clang-cl /Zs against the project's include directory on a scratch file containing `#include <windows.h>` followed by `#include <mpcabi/rpc.hpp>`: "stack.hpp(668,88): error: too few arguments provided to function-like macro invocation". The error disappears when NOMINMAX is defined. The library's own targets and tests hide the problem by defining NOMINMAX PRIVATE (CMakeLists.txt:38, 63, 136; tests/CMakeLists.txt:90, 109, 148), and the package consumer test never includes windows.h.

Proposal: Write (std::numeric_limits<std::size_t>::max)() in public headers, or use a detail helper. Add a CI grep (or clang-query check) that rejects unparenthesised min( / max( in include/. Add the windows.h-first consumer translation unit from the package-consumer item.

## [build should] Workflow hygiene: no permissions, concurrency or timeouts; floating runners and action tags (.github/workflows/ci.yml)

Problem: ci.yml has several gaps:
- No `permissions:` block, so GITHUB_TOKEN gets the repository default, which may be read-write.
- No `concurrency:` group, so superseded pushes keep running; `on: push` plus `pull_request` with no branch filter also runs everything twice for PR branches in the same repository.
- actions/checkout is referenced by the mutable tag @v4 (lines 18, 48, 57, 75). v4 targets the Node 20 runtime that GitHub is retiring, and it keeps persist-credentials=true.
- Linux jobs use the floating ubuntu-latest and whatever gcc/clang it ships, so an image bump changes compilers under -Werror without any commit (22.04 to 24.04 moved GCC 11 to 13 and Clang 14 to 18).
- No timeout-minutes, so a hung job runs for the default 360 minutes.
- No test logs are uploaded on failure, there is no Dependabot config, and nothing is cached.

Proposal: Add at top level: `permissions: contents: read` and `concurrency: {group: ${{ github.workflow }}-${{ github.ref }}, cancel-in-progress: true}`. Restrict push triggers to main and tags. Pin every action by full commit SHA with a version comment (checkout v5) and set persist-credentials: false. Use runs-on: ubuntu-24.04 and install explicit compiler versions (gcc-13/14, clang-18/19) in the matrix. Set timeout-minutes on each job. On failure, upload build/Testing/Temporary/LastTest.log with a pinned actions/upload-artifact. Add .github/dependabot.yml for github-actions. ccache is optional.

## [build should] CI matrix does not cover the configurations most likely to break (.github/workflows/ci.yml)

Problem: Every job writes its own cmake command line; none uses the presets. Every job forces MPCABI_FORCE_GTEST_SHIM=ON with EXAMPLES=ON and TESTS=ON. Never configured anywhere:
- the default real-GoogleTest path;
- EXAMPLES=OFF (what the coverage preset does);
- a library-only build (TESTS=OFF);
- the declared minimum CMake 3.20 (hosted images ship a much newer CMake);
- an older glibc;
- ARM64 (hosted ubuntu-24.04-arm and windows-11-arm runners exist; architecture support is undocumented);
- clang-cl;
- an add_subdirectory consumer.
The Linux validation listed in CONTRIBUTING.md:17-19 exists only as prose; nothing equivalent to the Windows full-validation script exists for Linux.

Proposal: Drive CI from presets or workflow presets, and add these legs:
- real GoogleTest (libgtest-dev, FORCE_GTEST_SHIM=OFF);
- EXAMPLES=OFF / coverage;
- TESTS=OFF plus install plus consumer;
- CMake 3.20 (via uvx cmake==3.20.* or pip);
- a rockylinux:8 container once the rt fix lands;
- clang-cl;
- an add_subdirectory consumer;
- either an ARM64 leg, or an explicit x86-64-only statement backed by a configure check.
Add scripts/run-linux-full-tests.sh (or a workflow preset) that mirrors the Windows script, so the release checklist can be executed.

## [build should] No ThreadSanitizer preset or job, although concurrency is the library's main risk (.github/workflows/ci.yml)

Problem: docs/synchronization.md declares itself normative for lock ownership and shutdown, and the CHANGELOG lists several race and wake-up fixes. Yet the only sanitizer job is ASan+UBSan (ci.yml:53-69), and there is no tsan preset. The tests' sanitizer detection (tests/test_multiprocess.cpp:19-26) recognises only address and undefined, so a TSan build would keep the short 10 s process timeouts and still run the fault-handler tests. Today nothing can detect data races in the in-process paths: listener and session state, worker reaping outside sessionsMutex_, and the callback registry.

Proposal: Add a tsan preset (Clang, -fsanitize=thread -O1 -g, signal backend) and a CI job with TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1. Extend MPCABI_TEST_SANITIZER_BUILD to __has_feature(thread_sanitizer) and __SANITIZE_THREAD__. Keep a reviewed tests/tsan.supp. Caveat: TSan models happens-before only within one process, and it sees two mappings of the same shared object as different memory. It complements the repeated multiprocess runs; it does not replace them.

## [build should] Version is duplicated in four places with no consistency check (include/mpcabi/version.hpp)

Problem: 0.17.2 is hard-coded in four places:
- project() in CMakeLists.txt:3;
- include/mpcabi/version.hpp:6-9 (MAJOR, MINOR, PATCH and STRING);
- scripts/run-windows-full-tests.ps1:95 (find_package(mpcabi 0.17.2 ...));
- the heading at CHANGELOG.md:3.
Nothing compares them. A release that bumps only project() ships headers that report the old version, and the Windows gate then either cannot find the package or tests the wrong one.

Proposal: Make version.hpp the single source of truth. Before project(), read it with file(STRINGS include/mpcabi/version.hpp _v REGEX ...MPCABI_VERSION_(MAJOR|MINOR|PATCH)...), extract the three numbers, and call project(mpcabi VERSION ${maj}.${min}.${pat}). Assert at configure time that MPCABI_VERSION_STRING matches. Have the PowerShell script read CMAKE_PROJECT_VERSION from the build's CMakeCache.txt instead of a literal. In the release workflow, check that tag, version and the top CHANGELOG heading agree. An alternative is generating version.hpp with configure_file, but that moves a public header into the binary directory.

## [build should] No defined release process: no release workflow, no compatibility notes, no tag-to-version check (CHANGELOG.md)

Problem: The tree has no release workflow (.github/workflows contains only ci.yml) and no source-archive generation. The local git repository was initialised from the archive (a single commit, 'intiial commit', no tags), so FetchContent users have no GIT_TAG to pin, and nothing ties this archive to a commit. CHANGELOG.md contains only 0.17.2. That entry has an unlabelled list followed by a separate 'Publication and synchronization hardening release' block, and has no date and no earlier history. It does not say whether ProtocolVersion (include/mpcabi/rpc/limits.hpp:75), HeapLayoutVersion (src/heap/shared_heap.cpp:46) or the C ABI changed; integrators need that to know whether old and new peers can interoperate.

Proposal: Adopt the Keep a Changelog format with an Unreleased section, dates, and a mandatory 'Compatibility' line per release covering ProtocolVersion, HeapLayoutVersion, C ABI and CMake package. Publish annotated tags vX.Y.Z. Add .github/workflows/release.yml, triggered on tag push, that:
- runs the full matrix;
- verifies that tag, version.hpp, project() and CHANGELOG agree;
- produces git-archive (or CPack source) tarballs with SHA256 checksums;
- creates the GitHub release.
Document these steps in CONTRIBUTING.md.

## [build should] SECURITY.md gives no concrete reporting channel (SECURITY.md)

Problem: SECURITY.md:12-15 says only: 'Use the repository's private security-reporting mechanism when available'. GitHub private vulnerability reporting is opt-in per repository, and someone who received an archive (like this download) sees no link. A person who finds a memory-safety bug in the parsing of untrusted wire metadata (the trust boundary the same file defines) therefore has no non-public channel. There is also no supported-versions table and no expected response time.

Proposal: Enable GitHub private vulnerability reporting and link its URL (.../security/advisories/new). Add a fallback maintainer contact (optionally with a PGP key), a supported-versions table (for example, only the latest 0.x minor), and an expected acknowledgement time.

## [build should] No compiled getting-started path; the quick start fails on stock Linux and pitfalls are undocumented (README.md)

Problem: The README's 'Minimal typed RPC' snippet is explicitly not compiled (README.md:102: 'This shows the API shape only'). examples/readme is a multi-mode test peer, not a starter. Neither example's CMakeLists.txt can be copied into a user project: both call the internal helpers mpcabi_apply_warnings and mpcabi_apply_coverage (examples/readme/CMakeLists.txt:10-11, examples/vector_math/CMakeLists.txt:5-6) and have no project() or find_package. There is no FetchContent snippet, and docs/README.md is only a link index. These pitfalls are documented nowhere:
- The default userfaultfd backend needs vm.unprivileged_userfaultfd=1 or CAP_SYS_PTRACE and is blocked by Docker's seccomp profile, so the Linux quick start and the remote example fail or skip silently on stock Ubuntu.
- -Werror is forced on vendored builds.
- The libraries are static-only, built with the /MD CRT, with no Debug postfix.
- NOMINMAX is required before <windows.h>.
- glibc 2.34 or later is required (or -lrt must be added).
- Windows 10 1803 or later is required.
- FORCE_GTEST_SHIM is required when GoogleTest is installed.
- All peers must be built from the same mpcabi minor version, because ProtocolVersion is strict.

Proposal: Add examples/minimal/{server.cpp, client.cpp, CMakeLists.txt} as a standalone consumer project: project(), then find_package(mpcabi 0.17 CONFIG) with a FetchContent fallback. Embed its sources verbatim in the README (snippet markers) so the README cannot drift, and build and run it in CI in both installed and add_subdirectory modes. Add docs/getting-started.md (install, consume, run two processes, platform prerequisites) and docs/sharp-bits.md with the list above, and put both first in docs/README.md. The docs need no extra toolchain (no Python or conda).

## [build nice] .clang-format-ignore matches nothing, and the format and tidy globs miss private headers (.clang-format-ignore)

Problem: All four patterns end with '/' (build*/, install*/, third_party/, tests/gtest_shim/). The clang-format 18 matcher never matches a file against them: a pattern must match the whole path, and '*' does not cross '/'. Verified in a scratch directory:
- with 'sub/' in the ignore file, sub/x.cpp is still checked;
- 'sub/*' ignores only direct children;
- 'sub/**' is not recursive.
As a result tests/gtest_shim/gtest_main.cpp stays in both the format and tidy lists (line 89 of build/claude-baseline/mpcabi_format_files.txt). In the other direction, the globs (CMakeLists.txt:153-163 and 195-203) cover include/*.h(pp), src/*.cpp and tests/*.cpp, but not src/**/*.hpp or tests/**/*.hpp. That leaves 7 private headers unchecked; one of them, src/os/posix/virtual_memory_posix.hpp, fails `clang-format --dry-run --Werror` without check-format noticing.

Proposal: Filter in CMake instead of relying on the ignore file: list(FILTER MPCABI_FORMAT_FILES EXCLUDE REGEX /tests/gtest_shim/), and the same for the tidy list. Add src/*.hpp, src/*.h, tests/*.hpp and tests/*.h to the format glob. For editor integrations, rewrite .clang-format-ignore with patterns clang-format understands (tests/gtest_shim/* and tests/gtest_shim/*/*) and remove entries for directories the globs never visit. Reformat virtual_memory_posix.hpp (whitespace only).

## [build nice] Install copies README.md files into the public include tree (CMakeLists.txt)

Problem: install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}) at CMakeLists.txt:238 has no FILES_MATCHING. It therefore installs <prefix>/include/mpcabi/detail/README.md and <prefix>/include/mpcabi/heap/detail/README.md next to the headers, and any future non-header file placed under include/ will ship as well.

Proposal: Use install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} FILES_MATCHING PATTERN *.h PATTERN *.hpp). If the boundary notes matter to users, move them under docs/, which is already installed into share/doc/mpcabi.

## [build nice] No pkg-config file and no CPack or source packaging (CMakeLists.txt)

Problem: Only CMake config files are installed (CMakeLists.txt:245-261). Consumers that do not use CMake (Meson, Make, Bazel rules_foreign_cc) have to guess two things. The static link order: -lmpcabi_heap -lmpcabi_thread -lmpcabi_os -pthread, plus -lrt on old glibc. The PUBLIC compile definition that mpcabi::heap exports: MPCABI_LINUX_FAULT_BACKEND_USERFAULTFD=1 or ..._SIGNAL=1 (CMakeLists.txt:140,143). There is no include(CPack), so no reproducible binary or source archive is produced; release archives appear to be made by hand.

Proposal: Configure a cmake/mpcabi.pc.in and install it to ${CMAKE_INSTALL_LIBDIR}/pkgconfig:
- Cflags: -I${includedir} plus the backend define;
- Libs: -L${libdir} -lmpcabi_heap -lmpcabi_thread -lmpcabi_os;
- Libs.private: -pthread [-lrt].
Add include(CPack) with TGZ/ZIP generators and a source generator (CPACK_SOURCE_IGNORE_FILES for build*/ and .git/), and call it from the release workflow.

## [build nice] The advertised stable C headers are never compiled as C (tests/CMakeLists.txt)

Problem: README.md:18 advertises <mpcabi/heap/c_api.h> and <mpcabi/c_api/error.h> as the stable C API, and project() enables the C language (CMakeLists.txt:3). Yet the repository has no .c translation unit: test_c_abi_contract.cpp is C++. A regression that breaks these headers for C compilers would ship unnoticed, for example a C++-only construct outside the __cplusplus guards, or reliance on C99 // comments if C89 support is ever claimed. Meanwhile enabling C makes a C compiler a hard configure requirement for vendoring parents, although nothing is compiled as C.

Proposal: Add tests/test_c_headers.c, which includes both headers and takes the address of every declared function. Build it as a CTest executable with C_STANDARD 99 (or 11), C_STANDARD_REQUIRED and the project's warning flags, linked against mpcabi::heap. If a C check is not wanted, drop C from project(LANGUAGES).

## [build nice] BUILD_SHARED_LIBS=ON breaks Windows builds of the tests and examples (examples/vector_math/CMakeLists.txt)

Problem: The mpcabi libraries are explicitly STATIC, but several helper libraries use add_library() without a type: mpcabi_vector_math_engine, _local and _remote_client (examples/vector_math/CMakeLists.txt:1, 8, 15) and the gtest shim (tests/CMakeLists.txt:2, 12). Packagers and some parent projects set -DBUILD_SHARED_LIBS=ON globally. On Windows these libraries then become DLLs with no dllexport, no import library is produced, and the shim's main() ends up inside a DLL. The top-level build fails at link time with LNK1104/LNK1181.

Proposal: Declare these build-internal helper libraries STATIC (or OBJECT) explicitly.

## [build nice] Missing community and maintenance files (.github/CODEOWNERS)

Problem: The tree has CONTRIBUTING.md and SECURITY.md, but is missing:
- CODE_OF_CONDUCT.md;
- .github/ISSUE_TEMPLATE: a bug template should ask for OS and kernel, vm.unprivileged_userfaultfd, fault backend, compiler and mpcabi version, the same data SECURITY.md asks reporters for;
- a PULL_REQUEST_TEMPLATE carrying the CONTRIBUTING checklist (a regression test for every race; preserve the docs/synchronization.md invariants);
- CODEOWNERS, to route reviews for docs/synchronization.md and include/mpcabi/rpc;
- .editorconfig: the 4-space, LF, 120-column rules from .clang-format and .gitattributes do not reach CMake, YAML, PowerShell or Markdown files;
- .github/dependabot.yml.

Proposal: Add:
- CODE_OF_CONDUCT.md (Contributor Covenant 2.1);
- bug and feature issue templates with the fields above;
- a PR template that mirrors CONTRIBUTING.md;
- CODEOWNERS for the synchronization-critical paths;
- an .editorconfig: root=true, end_of_line=lf, indent 4 for C++/CMake/PS1 files, indent 2 for YAML/JSON, max_line_length 120;
- dependabot for github-actions.

## [build nice] .gitignore misses directories created by the project's own docs and CI (.gitignore)

Problem: Only build/ is ignored as a build directory. docs/testing.md:67-73 tells users to configure into build_uffd/ and build_signal/. Linux executables have no extension, so build.ninja, Makefile, the test binaries and the mpcabi_*_files.txt lists in those directories show up as untracked files. CI installs to $PWD/install (ci.yml:42), and .clang-format-ignore anticipates install*/ and third_party/, but neither is ignored. Also not ignored: Visual Studio Open Folder state (.vs/; its default out/ is already covered), CMakeUserPresets.json (meant to stay user-local), clangd's .cache/, and *.profraw.

Proposal: Add /build*/, /install*/, /.vs/, CMakeUserPresets.json, .cache/, *.profraw, *.profdata, *.swp and *~. Alternatively, change docs/testing.md to use build/uffd and build/signal.

