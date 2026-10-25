cmake_minimum_required(VERSION 3.25)

include(cmake/CheckVersion.cmake)
project(mpcabi VERSION ${MPCABI_VERSION} LANGUAGES CXX)

set(MPCABI_LINUX_FAULT_BACKEND "userfaultfd" CACHE STRING "Linux fault backend: userfaultfd or signal")
set_property(CACHE MPCABI_LINUX_FAULT_BACKEND PROPERTY STRINGS signal userfaultfd)

if(PROJECT_IS_TOP_LEVEL AND (NOT DEFINED BUILD_TESTING OR BUILD_TESTING))
    set(MPCABI_DEFAULT_TESTS ON)
else()
    set(MPCABI_DEFAULT_TESTS OFF)
endif()
option(MPCABI_BUILD_TESTS "Build tests" ${MPCABI_DEFAULT_TESTS})
option(MPCABI_BUILD_EXAMPLES "Build examples" ${PROJECT_IS_TOP_LEVEL})
option(MPCABI_BUILD_BENCHMARKS "Build benchmarks" OFF)
option(MPCABI_INSTALL "Generate install rules" ${PROJECT_IS_TOP_LEVEL})
option(MPCABI_WARNINGS_AS_ERRORS "Treat warnings in mpcabi targets as errors" ${PROJECT_IS_TOP_LEVEL})
option(MPCABI_ENABLE_DEV_TARGETS "Define format, check-format, check-tidy and coverage" ${PROJECT_IS_TOP_LEVEL})
option(MPCABI_ALLOW_UNTESTED_ARCHITECTURE "Accept a 64-bit target other than x86-64, with a warning" OFF)
option(MPCABI_FORCE_GTEST_SHIM "Use local lightweight GTest shim" OFF)
option(MPCABI_REQUIRE_PYTHON_TEST "Fail the configure when uv, which runs the Python tests, is missing" OFF)
option(MPCABI_ENABLE_COVERAGE "Build with compiler coverage instrumentation" OFF)
set(MPCABI_SANITIZE "" CACHE STRING "Sanitizers of every target, for -fsanitize: address,undefined or thread")

if(MPCABI_SANITIZE)
    if(MSVC)
        message(FATAL_ERROR "MPCABI_SANITIZE needs GCC or Clang")
    endif()
    add_compile_options(-fsanitize=${MPCABI_SANITIZE} -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${MPCABI_SANITIZE})
    if(MPCABI_SANITIZE MATCHES "undefined")
        # A UBSan report then fails the test.
        add_compile_options(-fno-sanitize-recover=undefined)
    endif()
endif()

# A library-only build needs no C compiler.
if(MPCABI_BUILD_TESTS OR MPCABI_BUILD_EXAMPLES)
    enable_language(C)
endif()
if(PROJECT_IS_TOP_LEVEL)
    # Ninja and Makefiles generators define it empty.
    if("${CMAKE_EXPORT_COMPILE_COMMANDS}" STREQUAL "")
        set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
    endif()
    # Executables and DLLs in one directory, where Windows finds the DLLs.
    if(NOT DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY)
        set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
    endif()
endif()

include(CheckCXXSourceCompiles)
include(CheckCXXSymbolExists)
include(CheckIncludeFileCXX)
include(CMakePackageConfigHelpers)
include(GNUInstallDirs)

if(MINGW OR NOT CMAKE_SYSTEM_NAME MATCHES "^(Windows|Linux)$")
    message(FATAL_ERROR "mpcabi builds on Linux, and on Windows with MSVC or clang-cl; not on ${CMAKE_SYSTEM_NAME} "
                        "with ${CMAKE_CXX_COMPILER_ID}")
endif()
# A cross-compiling cl leaves CMAKE_SYSTEM_PROCESSOR at the host's value, so ask the compiler. Clang defines __x86_64__
# and _M_X64 for ARM64EC too.
check_cxx_source_compiles([[
#if !(defined(__x86_64__) || defined(_M_X64)) || defined(_M_ARM64EC)
#error not x86-64
#endif
int main() { return 0; }
]] MPCABI_TARGETS_X86_64)
if(NOT MPCABI_TARGETS_X86_64)
    set(architecture "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
    if(NOT architecture)
        set(architecture "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    if(MPCABI_ALLOW_UNTESTED_ARCHITECTURE)
        message(WARNING "mpcabi is untested on ${architecture}")
    else()
        message(FATAL_ERROR "mpcabi supports x86-64 only, not ${architecture}; MPCABI_ALLOW_UNTESTED_ARCHITECTURE=ON "
                            "accepts other 64-bit targets")
    endif()
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "mpcabi needs a 64-bit target; CMAKE_SIZEOF_VOID_P is ${CMAKE_SIZEOF_VOID_P}")
endif()

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/Config.cmake)

# Stops when limit `option` is below `minimum`, the smallest value the tests and examples pass with (small-limits).
function(mpcabi_require_limit option minimum)
    if(${option} LESS ${minimum})
        message(FATAL_ERROR "${option} is ${${option}}, but the tests and examples need at least ${minimum}; turn "
                            "MPCABI_BUILD_TESTS and MPCABI_BUILD_EXAMPLES off for a smaller value")
    endif()
endfunction()
if(MPCABI_BUILD_TESTS OR MPCABI_BUILD_EXAMPLES)
    mpcabi_require_limit(MPCABI_MAX_FUNCTION_COUNT 16)
    mpcabi_require_limit(MPCABI_MAX_CALLBACK_TYPE_COUNT 32)
    mpcabi_require_limit(MPCABI_MAX_CALLBACK_SLOT_COUNT 8)
    mpcabi_require_limit(MPCABI_MAX_CALLBACK_OBJECT_COUNT 9)
    mpcabi_require_limit(MPCABI_MAX_FRAME_DEPTH 8)
    mpcabi_require_limit(MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT 1)
    mpcabi_require_limit(MPCABI_MAX_OBJECT_NAME_BYTES 59)
    mpcabi_require_limit(MPCABI_MAX_HEAP_SEGMENT_COUNT 16)
    mpcabi_require_limit(MPCABI_MAX_FAULT_MAPPED_HEAPS 3)
endif()

find_package(Threads REQUIRED)

function(mpcabi_apply_warnings target)
    if(MSVC)
        # MSVC and clang-cl. /EHsc does not rely on CMAKE_CXX_FLAGS; clang-cl warns that /Zc:preprocessor is unused.
        target_compile_options(
            ${target}
            PRIVATE
                /W4
                $<$<COMPILE_LANGUAGE:CXX>:/permissive->
                $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>
                $<$<COMPILE_LANGUAGE:CXX>:/EHsc>
                $<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/Zc:preprocessor>)
    else()
        target_compile_options(
            ${target}
            PRIVATE
                -Wall
                -Wextra
                -Wpedantic
                -Wconversion
                -Wsign-conversion
                -Wshadow
                $<$<COMPILE_LANGUAGE:CXX>:-Wnon-virtual-dtor>
                $<$<COMPILE_LANGUAGE:CXX>:-Wold-style-cast>
                $<$<COMPILE_LANGUAGE:CXX>:-Woverloaded-virtual>)
    endif()
    set_property(TARGET ${target} PROPERTY COMPILE_WARNING_AS_ERROR ${MPCABI_WARNINGS_AS_ERRORS})
endfunction()

function(mpcabi_apply_coverage target)
    if(NOT MPCABI_ENABLE_COVERAGE)
        return()
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE --coverage -O0 -g)
        target_link_options(${target} PRIVATE --coverage)
    else()
        message(FATAL_ERROR "MPCABI_ENABLE_COVERAGE requires GCC or Clang")
    endif()
endfunction()

# Static or shared as BUILD_SHARED_LIBS says; <mpcabi/export.h> and mpcabiConfig.cmake record which.
add_library(mpcabi)
add_library(mpcabi::mpcabi ALIAS mpcabi)
get_target_property(type mpcabi TYPE)
string(COMPARE EQUAL "${type}" SHARED_LIBRARY MPCABI_SHARED)
configure_file(cmake/export.h.in ${MPCABI_GENERATED_INCLUDE_DIR}/mpcabi/export.h @ONLY)
target_compile_definitions(mpcabi PRIVATE MPCABI_BUILDING)
target_sources(
    mpcabi
    PRIVATE
        src/c_api/library.cpp src/c_api/status.cpp src/detail/last_error.cpp
        src/heap/c_api.cpp src/heap/fault_mapping_registry.cpp src/heap/shared_heap.cpp
        src/os/error.cpp src/os/shared_memory_common.cpp src/os/virtual_memory_common.cpp
        src/rpc/call.cpp src/rpc/client.cpp src/rpc/client_connection.cpp src/rpc/connection.cpp
        src/rpc/control_block.cpp src/rpc/error.cpp src/rpc/library_thread.cpp src/rpc/link.cpp src/rpc/listener.cpp
        src/rpc/names.cpp src/rpc/process_state.cpp src/rpc/server.cpp src/rpc/server_core.cpp src/rpc/stubs.cpp
        src/rpc/test_hooks.cpp src/rpc/thread_state.cpp src/rpc/trampolines.cpp src/rpc/version.cpp
        src/thread/shared_mutex_common.cpp src/thread/wait_word_common.cpp)
if(WIN32)
    target_sources(
        mpcabi
        PRIVATE
            src/os/windows/error.cpp src/os/windows/event.cpp src/os/windows/fault_mapping.cpp
            src/os/windows/initialization_gate.cpp src/os/windows/liveness.cpp src/os/windows/shared_memory.cpp
            src/os/windows/virtual_memory.cpp
            src/thread/windows/local_mutex.cpp src/thread/windows/shared_mutex.cpp src/thread/windows/wait_word.cpp)
    target_compile_definitions(mpcabi PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(mpcabi PUBLIC advapi32)
else()
    target_sources(
        mpcabi
        PRIVATE
            src/os/posix/error.cpp src/os/posix/event.cpp src/os/posix/liveness.cpp src/os/posix/shared_memory.cpp
            src/os/posix/virtual_memory.cpp
            src/thread/posix/local_mutex.cpp src/thread/posix/shared_mutex.cpp src/thread/posix/wait_word.cpp)
    if(MPCABI_LINUX_FAULT_BACKEND STREQUAL "userfaultfd")
        check_include_file_cxx(linux/userfaultfd.h MPCABI_HAVE_LINUX_USERFAULTFD_H)
        if(NOT MPCABI_HAVE_LINUX_USERFAULTFD_H)
            message(FATAL_ERROR "linux/userfaultfd.h was not found; configure with -DMPCABI_LINUX_FAULT_BACKEND=signal")
        endif()
        target_sources(mpcabi PRIVATE src/os/linux/fault_mapping_userfaultfd.cpp)
        target_compile_definitions(mpcabi PUBLIC MPCABI_LINUX_FAULT_BACKEND_USERFAULTFD=1)
    elseif(MPCABI_LINUX_FAULT_BACKEND STREQUAL "signal")
        target_sources(mpcabi PRIVATE src/os/posix/fault_mapping.cpp)
        target_compile_definitions(mpcabi PUBLIC MPCABI_LINUX_FAULT_BACKEND_SIGNAL=1)
    else()
        message(FATAL_ERROR "MPCABI_LINUX_FAULT_BACKEND must be userfaultfd or signal")
    endif()
    # glibc before 2.34 has shm_open in librt.
    check_cxx_symbol_exists(shm_open sys/mman.h MPCABI_SHM_OPEN_IN_LIBC)
    if(NOT MPCABI_SHM_OPEN_IN_LIBC)
        target_link_libraries(mpcabi PUBLIC rt)
    endif()
endif()
target_compile_features(mpcabi PUBLIC cxx_std_17)
target_include_directories(
    mpcabi
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${MPCABI_GENERATED_INCLUDE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(mpcabi PUBLIC Threads::Threads)
# A source that calls Client::get<T>() holds MPCABI_MAX_FUNCTION_COUNT thunks of T, 3 to 4 COFF sections each: above
# about 15000 functions MSVC needs /bigobj.
target_compile_options(mpcabi INTERFACE $<$<CXX_COMPILER_ID:MSVC>:/bigobj>)
# DEBUG_POSTFIX lets Debug and Release install into one prefix.
set_target_properties(
    mpcabi
    PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
               VERSION ${PROJECT_VERSION} SOVERSION ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR} DEBUG_POSTFIX d)
# No compiler PDB is installed beside a static library, so its objects hold their debug information.
if(MSVC AND NOT BUILD_SHARED_LIBS)
    set_property(TARGET mpcabi PROPERTY MSVC_DEBUG_INFORMATION_FORMAT $<$<CONFIG:Debug,RelWithDebInfo>:Embedded>)
endif()
# A shared library links all it uses; sanitizer runtimes are the exception, as they live in the executable.
if(NOT WIN32 AND NOT MPCABI_SANITIZE)
    target_link_options(mpcabi PRIVATE LINKER:--no-undefined)
endif()
mpcabi_apply_warnings(mpcabi)
mpcabi_apply_coverage(mpcabi)

# The targets of the four former libraries, each now the whole library.
foreach(component os thread rpc heap)
    add_library(mpcabi_${component} INTERFACE)
    add_library(mpcabi::${component} ALIAS mpcabi_${component})
    target_link_libraries(mpcabi_${component} INTERFACE mpcabi)
    set_target_properties(mpcabi_${component} PROPERTIES EXPORT_NAME ${component})
endforeach()

if(MPCABI_ENABLE_DEV_TARGETS)
    # Target names are global: below another project, these start with mpcabi-.
    if(PROJECT_IS_TOP_LEVEL)
        set(prefix "")
    else()
        set(prefix "mpcabi-")
    endif()

    set(globs include/*.h include/*.hpp)
    foreach(directory src tests examples benchmarks)
        list(APPEND globs ${directory}/*.c ${directory}/*.cpp ${directory}/*.h ${directory}/*.hpp)
    endforeach()
    file(GLOB_RECURSE MPCABI_FORMAT_FILES CONFIGURE_DEPENDS ${globs})
    list(FILTER MPCABI_FORMAT_FILES EXCLUDE REGEX "/tests/gtest_shim/")
    list(JOIN MPCABI_FORMAT_FILES "\n" MPCABI_FORMAT_FILE_CONTENT)
    set(MPCABI_FORMAT_FILE_LIST "${PROJECT_BINARY_DIR}/mpcabi_format_files.txt")
    file(WRITE "${MPCABI_FORMAT_FILE_LIST}" "${MPCABI_FORMAT_FILE_CONTENT}\n")
    find_program(CLANG_FORMAT_EXECUTABLE NAMES clang-format)
    if(CLANG_FORMAT_EXECUTABLE)
        add_custom_target(
            ${prefix}format
            COMMAND ${CMAKE_COMMAND}
                -DCLANG_FORMAT_EXECUTABLE=${CLANG_FORMAT_EXECUTABLE}
                -DMPCABI_FORMAT_FILE_LIST=${MPCABI_FORMAT_FILE_LIST}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/Format.cmake
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
        add_custom_target(
            ${prefix}check-format
            COMMAND ${CMAKE_COMMAND}
                -DCLANG_FORMAT_EXECUTABLE=${CLANG_FORMAT_EXECUTABLE}
                -DMPCABI_FORMAT_FILE_LIST=${MPCABI_FORMAT_FILE_LIST}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckFormat.cmake
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    else()
        add_custom_target(${prefix}check-format COMMAND ${CMAKE_COMMAND} -E false COMMENT "clang-format was not found")
    endif()

    # check-tidy reads compile_commands.json, which only the Ninja and Makefiles generators write.
    if(NOT CMAKE_EXPORT_COMPILE_COMMANDS OR NOT CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
        message(STATUS "No ${prefix}check-tidy: it needs CMAKE_EXPORT_COMPILE_COMMANDS and a Ninja or Makefiles "
                       "generator")
    else()
        # Visual Studio's clang-tidy 19 parses its STL; LLVM's on PATH may be older.
        find_program(CLANG_TIDY_EXECUTABLE NAMES clang-tidy-19 clang-tidy HINTS "$ENV{VCINSTALLDIR}Tools/Llvm/x64/bin")
        string(COMPARE EQUAL "${CMAKE_CXX_COMPILER_FRONTEND_VARIANT}" MSVC msvc_frontend)
        if(CLANG_TIDY_EXECUTABLE)
            add_custom_target(
                ${prefix}check-tidy
                COMMAND ${CMAKE_COMMAND}
                    -DCLANG_TIDY_EXECUTABLE=${CLANG_TIDY_EXECUTABLE}
                    -DMPCABI_BUILD_DIR=${CMAKE_BINARY_DIR}
                    -DMPCABI_MSVC_FRONTEND=${msvc_frontend}
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckTidy.cmake
                WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
        else()
            add_custom_target(${prefix}check-tidy COMMAND ${CMAKE_COMMAND} -E false COMMENT "clang-tidy was not found")
        endif()
    endif()

    if(MPCABI_ENABLE_COVERAGE)
        add_custom_target(
            ${prefix}coverage
            COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure --timeout 180
            COMMAND ${CMAKE_COMMAND} -E echo "Coverage data is next to the object files; gcov or llvm-cov renders it."
            WORKING_DIRECTORY ${PROJECT_BINARY_DIR})
    endif()
endif()

if(MPCABI_BUILD_EXAMPLES)
    add_subdirectory(examples/minimal)
    add_subdirectory(examples/tutorial)
    add_subdirectory(examples/heap_proxy)
    add_subdirectory(examples/vector_math)
    add_subdirectory(examples/c_facade)
endif()

if(MPCABI_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()

if(MPCABI_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

include(cmake/Docs.cmake)

if(MPCABI_INSTALL)
    install(
        TARGETS mpcabi mpcabi_os mpcabi_thread mpcabi_rpc mpcabi_heap
        EXPORT mpcabiTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    if(MSVC AND BUILD_SHARED_LIBS)
        # Release builds link without a PDB.
        install(FILES $<TARGET_PDB_FILE:mpcabi> DESTINATION ${CMAKE_INSTALL_BINDIR} OPTIONAL)
    endif()
    install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp")
    install(
        FILES
            ${MPCABI_GENERATED_INCLUDE_DIR}/mpcabi/config_values.hpp
            ${MPCABI_GENERATED_INCLUDE_DIR}/mpcabi/export.h
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/mpcabi)
    install(
        FILES LICENSE README.md CHANGELOG.md SECURITY.md CONTRIBUTING.md
        DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/mpcabi)
    # docs/doxygen holds the input of the API reference.
    install(
        DIRECTORY docs/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/mpcabi/docs
        FILES_MATCHING
        PATTERN "*.md"
        PATTERN doxygen EXCLUDE)
    install(
        EXPORT mpcabiTargets
        NAMESPACE mpcabi::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/mpcabi)
    if(NOT WIN32)
        set(MPCABI_CONFIG_FAULT_BACKEND ${MPCABI_LINUX_FAULT_BACKEND})
    endif()
    configure_package_config_file(
        cmake/mpcabiConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/mpcabiConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/mpcabi)
    # A 0.x minor release may break the API.
    if(PROJECT_VERSION_MAJOR EQUAL 0)
        set(compatibility SameMinorVersion)
    else()
        set(compatibility SameMajorVersion)
    endif()
    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/mpcabiConfigVersion.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY ${compatibility})
    install(
        FILES
            ${CMAKE_CURRENT_BINARY_DIR}/mpcabiConfig.cmake
            ${CMAKE_CURRENT_BINARY_DIR}/mpcabiConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/mpcabi)
    # The prefix is relative to the .pc file, so the installed tree can move. With Debug and Release in one prefix,
    # pkg-config links the configuration installed last.
    if(NOT WIN32)
        set(MPCABI_PC_PREFIX "${CMAKE_INSTALL_PREFIX}")
        cmake_path(RELATIVE_PATH MPCABI_PC_PREFIX BASE_DIRECTORY "${CMAKE_INSTALL_FULL_LIBDIR}/pkgconfig")
        file(READ cmake/mpcabi.pc.in pc)
        string(CONFIGURE "${pc}" pc @ONLY)
        file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/mpcabi.pc CONTENT "${pc}")
        install(FILES ${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/mpcabi.pc DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
    endif()

    # An archive of the install tree, and one of the sources. Not below another project, whose CPack settings these
    # would replace.
    if(PROJECT_IS_TOP_LEVEL)
        if(WIN32)
            set(CPACK_GENERATOR ZIP)
        else()
            set(CPACK_GENERATOR TGZ)
        endif()
        set(CPACK_SOURCE_GENERATOR TGZ)
        set(CPACK_VERBATIM_VARIABLES ON)
        # CPack matches absolute paths: the pattern starts with the source directory, its regex characters escaped.
        string(REGEX REPLACE "([][+.*?()^$|\\])" "\\\\\\1" source_regex "${PROJECT_SOURCE_DIR}")
        set(CPACK_SOURCE_IGNORE_FILES "^${source_regex}/(\\.git(/|$)|build[^/]*/|install[^/]*/)")
        include(CPack)
    endif()
endif()
