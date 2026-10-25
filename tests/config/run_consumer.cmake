# Configures, builds and installs mpcabi with MPCABI_MAX_FUNCTION_COUNT=8, static or shared as BUILD_SHARED_LIBS says,
# then builds and runs a consumer of the installed package. Run with cmake -P; see tests/CMakeLists.txt for the
# variables it expects.

foreach(required MPCABI_SOURCE_DIR WORK_DIR CONSUMER_SOURCE_DIR GENERATOR BUILD_TYPE)
    if(NOT DEFINED ${required} OR "${${required}}" STREQUAL "")
        message(FATAL_ERROR "run_consumer.cmake: ${required} is not set")
    endif()
endforeach()

if(DEFINED ENV_FILE AND EXISTS "${ENV_FILE}")
    include("${ENV_FILE}")
endif()

set(toolchain_arguments "")
if(DEFINED GENERATOR_PLATFORM AND NOT "${GENERATOR_PLATFORM}" STREQUAL "")
    list(APPEND toolchain_arguments -A "${GENERATOR_PLATFORM}")
endif()
# Visual Studio generators pick the compiler and build tool themselves.
set(forwarded_variables CMAKE_TOOLCHAIN_FILE)
if(NOT GENERATOR MATCHES "^Visual Studio")
    list(APPEND forwarded_variables CMAKE_C_COMPILER CMAKE_CXX_COMPILER CMAKE_MAKE_PROGRAM)
endif()
foreach(variable IN LISTS forwarded_variables)
    if(DEFINED ${variable} AND NOT "${${variable}}" STREQUAL "")
        list(APPEND toolchain_arguments "-D${variable}=${${variable}}")
    endif()
endforeach()

function(run_step label)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "${label} failed (${result}):\n${output}")
    endif()
    message(STATUS "${label}: ok")
endfunction()

file(REMOVE_RECURSE "${WORK_DIR}")
set(library_build "${WORK_DIR}/m")
set(install_prefix "${WORK_DIR}/i")
set(consumer_build "${WORK_DIR}/c")

run_step(
    "configure mpcabi"
    "${CMAKE_COMMAND}" -S "${MPCABI_SOURCE_DIR}" -B "${library_build}" -G "${GENERATOR}" ${toolchain_arguments}
    "-DCMAKE_BUILD_TYPE=${BUILD_TYPE}" "-DCMAKE_INSTALL_PREFIX=${install_prefix}" -DMPCABI_BUILD_TESTS=OFF
    -DMPCABI_BUILD_EXAMPLES=OFF -DMPCABI_INSTALL=ON "-DMPCABI_LINUX_FAULT_BACKEND=${FAULT_BACKEND}"
    -DMPCABI_MAX_FUNCTION_COUNT=8 "-DBUILD_SHARED_LIBS=${BUILD_SHARED_LIBS}")
run_step("build and install mpcabi" "${CMAKE_COMMAND}" --build "${library_build}" --config "${BUILD_TYPE}" --target
         install --parallel)
run_step(
    "configure consumer"
    "${CMAKE_COMMAND}" -S "${CONSUMER_SOURCE_DIR}" -B "${consumer_build}" -G "${GENERATOR}" ${toolchain_arguments}
    "-DCMAKE_BUILD_TYPE=${BUILD_TYPE}" "-DCMAKE_PREFIX_PATH=${install_prefix}")
run_step("build consumer" "${CMAKE_COMMAND}" --build "${consumer_build}" --config "${BUILD_TYPE}")

file(GLOB_RECURSE consumer_executables "${consumer_build}/mpcabi_config_consumer" "${consumer_build}/mpcabi_config_consumer.exe")
if(NOT consumer_executables)
    message(FATAL_ERROR "the consumer executable was not produced")
endif()
list(GET consumer_executables 0 consumer_executable)
# Windows finds a shared mpcabi.dll through PATH.
if(CMAKE_HOST_WIN32)
    file(TO_NATIVE_PATH "${install_prefix}/bin" bin_directory)
    set(ENV{PATH} "${bin_directory};$ENV{PATH}")
endif()
execute_process(COMMAND "${consumer_executable}" RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
message(STATUS "${output}")
if(NOT result EQUAL 0)
    message(FATAL_ERROR "the consumer failed (${result})")
endif()
