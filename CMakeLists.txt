cmake_minimum_required(VERSION 3.20)

project(mpcabi VERSION 0.17.2 LANGUAGES C CXX)

set(MPCABI_LINUX_FAULT_BACKEND "userfaultfd" CACHE STRING "Linux fault backend: userfaultfd or signal")
set_property(CACHE MPCABI_LINUX_FAULT_BACKEND PROPERTY STRINGS signal userfaultfd)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(MPCABI_DEFAULT_TOP_LEVEL_ON ON)
else()
    set(MPCABI_DEFAULT_TOP_LEVEL_ON OFF)
endif()

option(MPCABI_BUILD_TESTS "Build tests" ${MPCABI_DEFAULT_TOP_LEVEL_ON})
option(MPCABI_BUILD_EXAMPLES "Build examples" ${MPCABI_DEFAULT_TOP_LEVEL_ON})
option(MPCABI_INSTALL "Generate install rules" ${MPCABI_DEFAULT_TOP_LEVEL_ON})
option(MPCABI_FORCE_GTEST_SHIM "Use local lightweight GTest shim" OFF)
option(MPCABI_ENABLE_COVERAGE "Build with compiler coverage instrumentation" OFF)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

find_package(Threads REQUIRED)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_library(mpcabi_os STATIC src/c_api/error.cpp)
add_library(mpcabi::os ALIAS mpcabi_os)
target_compile_features(mpcabi_os PUBLIC cxx_std_17)
target_include_directories(
    mpcabi_os
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_sources(mpcabi_os PRIVATE src/os/error.cpp src/os/shared_memory_common.cpp src/os/virtual_memory_common.cpp)
if(WIN32)
    target_sources(mpcabi_os PRIVATE src/os/windows/error.cpp src/os/windows/shared_memory.cpp src/os/windows/event.cpp src/os/windows/virtual_memory.cpp)
    target_compile_definitions(mpcabi_os PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
else()
    target_sources(mpcabi_os PRIVATE src/os/posix/error.cpp src/os/posix/shared_memory.cpp src/os/posix/event.cpp)
    target_link_libraries(mpcabi_os PUBLIC Threads::Threads)
    if(MPCABI_LINUX_FAULT_BACKEND STREQUAL "userfaultfd")
        target_sources(mpcabi_os PRIVATE src/os/posix/virtual_memory_userfaultfd.cpp)
    elseif(MPCABI_LINUX_FAULT_BACKEND STREQUAL "signal")
        target_sources(mpcabi_os PRIVATE src/os/posix/virtual_memory_signal.cpp)
    else()
        message(FATAL_ERROR "MPCABI_LINUX_FAULT_BACKEND must be userfaultfd or signal")
    endif()
endif()
set_target_properties(mpcabi_os PROPERTIES EXPORT_NAME os)

add_library(mpcabi_thread STATIC src/thread/context.cpp src/thread/shared_sync_common.cpp)
add_library(mpcabi::thread ALIAS mpcabi_thread)
target_compile_features(mpcabi_thread PUBLIC cxx_std_17)
target_include_directories(
    mpcabi_thread
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(mpcabi_thread PUBLIC mpcabi::os)
if(WIN32)
    target_sources(mpcabi_thread PRIVATE src/thread/windows/local_mutex.cpp src/thread/windows/shared_sync.cpp)
    target_compile_definitions(mpcabi_thread PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
else()
    target_sources(mpcabi_thread PRIVATE src/thread/posix/local_mutex.cpp src/thread/posix/shared_sync.cpp)
    target_link_libraries(mpcabi_thread PUBLIC Threads::Threads)
endif()
set_target_properties(mpcabi_thread PROPERTIES EXPORT_NAME thread)

add_library(mpcabi_rpc INTERFACE)
add_library(mpcabi::rpc ALIAS mpcabi_rpc)
target_compile_features(mpcabi_rpc INTERFACE cxx_std_17)
target_include_directories(
    mpcabi_rpc
    INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(mpcabi_rpc INTERFACE mpcabi::thread)
set_target_properties(mpcabi_rpc PROPERTIES EXPORT_NAME rpc)

function(mpcabi_apply_warnings target)
    if(MSVC)
        target_compile_options(
            ${target}
            PRIVATE
                /W4
                /WX
                $<$<COMPILE_LANGUAGE:CXX>:/permissive->
                $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>
                $<$<COMPILE_LANGUAGE:CXX>:/Zc:preprocessor>)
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
                -Werror
                $<$<COMPILE_LANGUAGE:CXX>:-Wnon-virtual-dtor>
                $<$<COMPILE_LANGUAGE:CXX>:-Wold-style-cast>
                $<$<COMPILE_LANGUAGE:CXX>:-Woverloaded-virtual>)
    endif()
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

mpcabi_apply_warnings(mpcabi_os)
mpcabi_apply_coverage(mpcabi_os)
mpcabi_apply_warnings(mpcabi_thread)
mpcabi_apply_coverage(mpcabi_thread)

add_library(mpcabi_heap STATIC src/heap/shared_heap.cpp src/heap/c_api.cpp src/heap/fault_mapping_registry.cpp)
add_library(mpcabi::heap ALIAS mpcabi_heap)
target_compile_features(mpcabi_heap PUBLIC cxx_std_17)
target_include_directories(
    mpcabi_heap
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(mpcabi_heap PUBLIC mpcabi::rpc)
if(WIN32)
    target_sources(mpcabi_heap PRIVATE src/os/windows/fault_mapping.cpp)
    target_compile_definitions(mpcabi_heap PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
else()
    if(MPCABI_LINUX_FAULT_BACKEND STREQUAL "userfaultfd")
        target_sources(mpcabi_heap PRIVATE src/os/linux/fault_mapping_userfaultfd.cpp)
        target_compile_definitions(mpcabi_heap PUBLIC MPCABI_LINUX_FAULT_BACKEND_USERFAULTFD=1)
    elseif(MPCABI_LINUX_FAULT_BACKEND STREQUAL "signal")
        target_sources(mpcabi_heap PRIVATE src/os/posix/fault_mapping.cpp)
        target_compile_definitions(mpcabi_heap PUBLIC MPCABI_LINUX_FAULT_BACKEND_SIGNAL=1)
    else()
        message(FATAL_ERROR "MPCABI_LINUX_FAULT_BACKEND must be userfaultfd or signal")
    endif()
endif()
set_target_properties(mpcabi_heap PROPERTIES EXPORT_NAME heap)
set_target_properties(mpcabi_os mpcabi_thread mpcabi_heap PROPERTIES POSITION_INDEPENDENT_CODE ON)
mpcabi_apply_warnings(mpcabi_heap)
mpcabi_apply_coverage(mpcabi_heap)

file(
    GLOB_RECURSE MPCABI_FORMAT_FILES
    CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/include/*.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/*.h
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/*.hpp)
string(REPLACE ";" "\n" MPCABI_FORMAT_FILE_CONTENT "${MPCABI_FORMAT_FILES}")
set(MPCABI_FORMAT_FILE_LIST "${CMAKE_BINARY_DIR}/mpcabi_format_files.txt")
file(WRITE "${MPCABI_FORMAT_FILE_LIST}" "${MPCABI_FORMAT_FILE_CONTENT}\n")
find_program(CLANG_FORMAT_EXECUTABLE NAMES clang-format)
if(CLANG_FORMAT_EXECUTABLE)
    add_custom_target(
        format
        COMMAND ${CMAKE_COMMAND}
            -DCLANG_FORMAT_EXECUTABLE=${CLANG_FORMAT_EXECUTABLE}
            -DMPCABI_FORMAT_FILE_LIST=${MPCABI_FORMAT_FILE_LIST}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/Format.cmake
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    add_custom_target(
        check-format
        COMMAND ${CMAKE_COMMAND}
            -DCLANG_FORMAT_EXECUTABLE=${CLANG_FORMAT_EXECUTABLE}
            -DMPCABI_FORMAT_FILE_LIST=${MPCABI_FORMAT_FILE_LIST}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckFormat.cmake
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
else()
    add_custom_target(check-format COMMAND ${CMAKE_COMMAND} -E false COMMENT "clang-format was not found")
endif()

if(MPCABI_ENABLE_COVERAGE)
    add_custom_target(
        coverage
        COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
        COMMAND ${CMAKE_COMMAND} -E echo "Coverage data generated next to object files; use gcov/llvm-cov in your environment to render reports."
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
endif()

file(
    GLOB_RECURSE MPCABI_TIDY_FILES
    CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp
    ${CMAKE_CURRENT_SOURCE_DIR}/include/*.h
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/*.c)
string(REPLACE ";" "\n" MPCABI_TIDY_FILE_CONTENT "${MPCABI_TIDY_FILES}")
set(MPCABI_TIDY_FILE_LIST "${CMAKE_BINARY_DIR}/mpcabi_tidy_files.txt")
file(WRITE "${MPCABI_TIDY_FILE_LIST}" "${MPCABI_TIDY_FILE_CONTENT}\n")
find_program(CLANG_TIDY_EXECUTABLE NAMES clang-tidy)
if(CLANG_TIDY_EXECUTABLE)
    add_custom_target(
        check-tidy
        COMMAND ${CMAKE_COMMAND}
            -DCLANG_TIDY_EXECUTABLE=${CLANG_TIDY_EXECUTABLE}
            -DMPCABI_TIDY_FILE_LIST=${MPCABI_TIDY_FILE_LIST}
            -DMPCABI_BUILD_DIR=${CMAKE_BINARY_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckTidy.cmake
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
else()
    add_custom_target(check-tidy COMMAND ${CMAKE_COMMAND} -E false COMMENT "clang-tidy was not found")
endif()

if(MPCABI_BUILD_EXAMPLES)
    add_subdirectory(examples/readme)
    add_subdirectory(examples/vector_math)
endif()

if(MPCABI_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(MPCABI_INSTALL)
    install(
        TARGETS mpcabi_os mpcabi_thread mpcabi_rpc mpcabi_heap
        EXPORT mpcabiTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(
        FILES LICENSE README.md CHANGELOG.md SECURITY.md CONTRIBUTING.md
        DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/mpcabi)
    install(
        DIRECTORY docs/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/mpcabi/docs)
    install(
        EXPORT mpcabiTargets
        NAMESPACE mpcabi::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/mpcabi)
    configure_package_config_file(
        cmake/mpcabiConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/mpcabiConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/mpcabi)
    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/mpcabiConfigVersion.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion)
    install(
        FILES
            ${CMAKE_CURRENT_BINARY_DIR}/mpcabiConfig.cmake
            ${CMAKE_CURRENT_BINARY_DIR}/mpcabiConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/mpcabi)
endif()
