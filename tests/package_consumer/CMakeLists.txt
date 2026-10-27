# Uses mpcabi the way another project does; ctest runs the result. MPCABI_CONSUMER_MODE selects how:
#   installed   find_package(mpcabi <MPCABI_EXPECTED_VERSION> CONFIG REQUIRED COMPONENTS rpc heap)
#   pkg-config  pkg_check_modules on mpcabi>=0.1, then a check that its version is <MPCABI_EXPECTED_VERSION>
#   c-only      a project with C alone enabled, linking the installed package
#   subproject  FetchContent of this source tree under a parent that defines format, check-format and coverage and
#               exports a static library linking mpcabi::heap
# CMAKE_PREFIX_PATH or PKG_CONFIG_PATH points at the install prefix. Except in c-only, examples/minimal builds against
# the same mpcabi and its server and client run once.
cmake_minimum_required(VERSION 3.25)
project(mpcabi_package_consumer LANGUAGES C)

set(MPCABI_CONSUMER_MODE "installed" CACHE STRING "installed, pkg-config, c-only or subproject")
set(MPCABI_EXPECTED_VERSION "" CACHE STRING "Version of the installed package")
if(NOT MPCABI_EXPECTED_VERSION AND NOT MPCABI_CONSUMER_MODE STREQUAL "subproject")
    message(FATAL_ERROR "set MPCABI_EXPECTED_VERSION to the version of the installed mpcabi")
endif()
set(CMAKE_COMPILE_WARNING_AS_ERROR ON)
if(MSVC)
    add_compile_options(/W4)
else()
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
enable_testing()

if(MPCABI_CONSUMER_MODE STREQUAL "c-only")
    find_package(mpcabi ${MPCABI_EXPECTED_VERSION} CONFIG REQUIRED COMPONENTS heap)
    add_executable(consumer_c c99.c)
    target_compile_definitions(consumer_c PRIVATE MPCABI_CONSUMER_C_MAIN)
    target_link_libraries(consumer_c PRIVATE mpcabi::heap)
    add_test(NAME consumer_c COMMAND consumer_c)
    return()
endif()

enable_language(CXX)
if(MPCABI_CONSUMER_MODE STREQUAL "installed")
    find_package(mpcabi ${MPCABI_EXPECTED_VERSION} CONFIG REQUIRED COMPONENTS rpc heap)
    set(libraries mpcabi::rpc mpcabi::heap)
elseif(MPCABI_CONSUMER_MODE STREQUAL "pkg-config")
    #! [pkg-config]
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(mpcabi REQUIRED IMPORTED_TARGET mpcabi>=0.1)
    #! [pkg-config]
    if(NOT mpcabi_VERSION STREQUAL MPCABI_EXPECTED_VERSION)
        message(FATAL_ERROR "mpcabi.pc gives version ${mpcabi_VERSION}, not ${MPCABI_EXPECTED_VERSION}")
    endif()
    set(libraries PkgConfig::mpcabi)
elseif(MPCABI_CONSUMER_MODE STREQUAL "subproject")
    add_custom_target(format)
    add_custom_target(check-format)
    add_custom_target(coverage)
    set(MPCABI_INSTALL ON)
    include(FetchContent)
    FetchContent_Declare(mpcabi SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../..")
    FetchContent_MakeAvailable(mpcabi)
    set(libraries mpcabi::rpc mpcabi::heap)
else()
    message(FATAL_ERROR "MPCABI_CONSUMER_MODE is '${MPCABI_CONSUMER_MODE}'")
endif()

add_library(consumer_c99 STATIC c99.c)
target_link_libraries(consumer_c99 PUBLIC ${libraries})
if(MPCABI_CONSUMER_MODE STREQUAL "subproject")
    install(TARGETS consumer_c99 EXPORT consumerTargets)
    install(EXPORT consumerTargets DESTINATION lib/cmake/consumer)
endif()
add_executable(consumer main.cpp $<$<PLATFORM_ID:Windows>:windows_first.cpp>)
target_link_libraries(consumer PRIVATE consumer_c99)
add_test(NAME consumer COMMAND consumer)

# examples/minimal links mpcabi::rpc, which pkg-config mode defines from the .pc file.
if(MPCABI_CONSUMER_MODE STREQUAL "pkg-config")
    add_library(mpcabi::rpc INTERFACE IMPORTED)
    target_link_libraries(mpcabi::rpc INTERFACE PkgConfig::mpcabi)
endif()
add_subdirectory(../../examples/minimal minimal)
add_test(
    NAME minimal
    COMMAND
        ${CMAKE_COMMAND} -DSERVER=$<TARGET_FILE:mpcabi_minimal_server> -DCLIENT=$<TARGET_FILE:mpcabi_minimal_client>
        -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/../../examples/minimal/expected_output.txt
        -P ${CMAKE_CURRENT_SOURCE_DIR}/run_minimal.cmake)
