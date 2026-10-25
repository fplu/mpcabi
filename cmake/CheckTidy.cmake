# Runs clang-tidy 19 on every translation unit of MPCABI_BUILD_DIR/compile_commands.json under src/, tests/,
# examples/ and benchmarks/, in parallel, and fails if any reports a diagnostic. It skips the GoogleTest shim; the
# translation units that must fail to compile are not in that file (EXPORT_COMPILE_COMMANDS OFF).
# cmake -DCLANG_TIDY_EXECUTABLE=<path> -DMPCABI_BUILD_DIR=<build> [-DMPCABI_MSVC_FRONTEND=ON] -P CheckTidy.cmake
cmake_minimum_required(VERSION 3.25)

if(NOT CLANG_TIDY_EXECUTABLE OR NOT MPCABI_BUILD_DIR)
    message(FATAL_ERROR "CheckTidy.cmake needs CLANG_TIDY_EXECUTABLE and MPCABI_BUILD_DIR")
endif()
execute_process(COMMAND "${CLANG_TIDY_EXECUTABLE}" --version OUTPUT_VARIABLE version)
if(NOT version MATCHES "LLVM version (19\\.[0-9.]+)")
    message(FATAL_ERROR "check-tidy needs clang-tidy 19; ${CLANG_TIDY_EXECUTABLE} reports '${version}'")
endif()
message(STATUS "clang-tidy ${CMAKE_MATCH_1}: ${CLANG_TIDY_EXECUTABLE}")

get_filename_component(source_dir "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
file(READ "${MPCABI_BUILD_DIR}/compile_commands.json" commands)
string(JSON count LENGTH "${commands}")
math(EXPR last "${count} - 1")
set(files "")
foreach(index RANGE ${last})
    string(JSON file GET "${commands}" ${index} file)
    file(TO_CMAKE_PATH "${file}" file)
    file(RELATIVE_PATH relative "${source_dir}" "${file}")
    if(relative MATCHES "^(src|tests|examples|benchmarks)/" AND NOT relative MATCHES "^tests/gtest_shim/")
        list(APPEND files "${file}")
    endif()
endforeach()
list(REMOVE_DUPLICATES files)
if(NOT files)
    message(FATAL_ERROR "${MPCABI_BUILD_DIR}/compile_commands.json lists no project translation unit")
endif()

# MSVC command lines carry flags clang ignores, such as /Zc:preprocessor. A clang-tidy without clang's headers, like
# the one of Visual Studio, reads the UCRT's <stddef.h>, whose offsetof is no constant expression for clang;
# _CRT_USE_BUILTIN_OFFSETOF selects the builtin that clang's own <stddef.h> uses.
set(arguments "")
if(MPCABI_MSVC_FRONTEND)
    set(arguments "--extra-arg=-Wno-unused-command-line-argument --extra-arg=-D_CRT_USE_BUILTIN_OFFSETOF")
endif()

# CTest runs one clang-tidy per file, as many at once as there are cores, and lists every file that failed. It runs
# them in the source directory: clang-tidy 19 reads HeaderFilterRegex from the .clang-tidy of its working directory.
set(tests "")
foreach(file IN LISTS files)
    file(RELATIVE_PATH name "${source_dir}" "${file}")
    string(APPEND tests "add_test([==[${name}]==] [==[${CLANG_TIDY_EXECUTABLE}]==] --quiet -p "
                        "[==[${MPCABI_BUILD_DIR}]==] ${arguments} [==[${file}]==])\n"
                        "set_tests_properties([==[${name}]==] PROPERTIES WORKING_DIRECTORY [==[${source_dir}]==])\n")
endforeach()
set(test_dir "${MPCABI_BUILD_DIR}/mpcabi-tidy")
file(REMOVE_RECURSE "${test_dir}")
file(WRITE "${test_dir}/CTestTestfile.cmake" "${tests}")
cmake_host_system_information(RESULT jobs QUERY NUMBER_OF_LOGICAL_CORES)
execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${test_dir}" --output-on-failure -j ${jobs}
                RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "clang-tidy reported diagnostics in the files listed above")
endif()
