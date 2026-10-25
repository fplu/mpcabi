# The main() of every test executable, with GoogleTest, or with the shim when MPCABI_FORCE_GTEST_SHIM is ON or
# GoogleTest is not found. Each executable defines mpcabi::test::prepare(); support/test_prepare.cpp holds the one of
# executables without arguments.
if(NOT MPCABI_FORCE_GTEST_SHIM)
    find_package(GTest QUIET)
endif()
add_library(mpcabi_test_main STATIC support/test_main.cpp)
if(MPCABI_FORCE_GTEST_SHIM OR NOT GTest_FOUND)
    target_include_directories(mpcabi_test_main PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/gtest_shim)
else()
    target_link_libraries(mpcabi_test_main PUBLIC GTest::gtest)
endif()
target_compile_features(mpcabi_test_main PUBLIC cxx_std_17)
mpcabi_apply_warnings(mpcabi_test_main)
mpcabi_apply_coverage(mpcabi_test_main)

# Sets the labels of the tests and the TIMEOUT that follows from them: 900 s with config, 180 s with multiprocess,
# example, shared, python or docs, 120 s otherwise, and three times that with MPCABI_SANITIZE.
function(mpcabi_label_tests labels)
    if("config" IN_LIST labels)
        set(timeout 900)
    elseif(labels MATCHES "(^|;)(multiprocess|example|shared|python|docs)(;|$)")
        set(timeout 180)
    else()
        set(timeout 120)
    endif()
    if(MPCABI_SANITIZE)
        math(EXPR timeout "${timeout} * 3")
    endif()
    set_tests_properties(${ARGN} PROPERTIES LABELS "${labels}" TIMEOUT ${timeout})
endfunction()

function(mpcabi_add_library_test target labels)
    add_executable(${target} ${ARGN} support/test_prepare.cpp)
    target_compile_features(${target} PRIVATE cxx_std_17)
    target_link_libraries(${target} PRIVATE mpcabi_test_main)
    mpcabi_apply_warnings(${target})
    mpcabi_apply_coverage(${target})
    add_test(NAME ${target} COMMAND ${target})
    mpcabi_label_tests("${labels}" ${target})
endfunction()

mpcabi_add_library_test(mpcabi_os_tests os test_os.cpp)
target_link_libraries(mpcabi_os_tests PRIVATE mpcabi::os)

if(WIN32)
    set(MPCABI_TEST_PROCESS_SOURCE support/process_windows.cpp)
    set(MPCABI_TEST_CLEANUP_SOURCE support/shared_memory_cleanup_windows.cpp)
else()
    set(MPCABI_TEST_PROCESS_SOURCE support/process_posix.cpp)
    set(MPCABI_TEST_CLEANUP_SOURCE support/shared_memory_cleanup_posix.cpp)
endif()

# Child process of the synchronization tests: holds locks or tokens in another process and gets killed.
add_executable(mpcabi_sync_child sync_child.cpp)
target_compile_features(mpcabi_sync_child PRIVATE cxx_std_17)
target_include_directories(mpcabi_sync_child PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mpcabi_sync_child PRIVATE mpcabi::heap)
mpcabi_apply_warnings(mpcabi_sync_child)
mpcabi_apply_coverage(mpcabi_sync_child)

mpcabi_add_library_test(mpcabi_thread_tests thread test_thread.cpp ${MPCABI_TEST_PROCESS_SOURCE})
target_link_libraries(mpcabi_thread_tests PRIVATE mpcabi::thread)
target_include_directories(mpcabi_thread_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(mpcabi_thread_tests PRIVATE "MPCABI_TEST_SYNC_CHILD=\"$<TARGET_FILE:mpcabi_sync_child>\"")
add_dependencies(mpcabi_thread_tests mpcabi_sync_child)
if(WIN32)
    target_compile_definitions(mpcabi_thread_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()

mpcabi_add_library_test(mpcabi_rpc_tests rpc test_stack.cpp test_registry.cpp test_rpc.cpp test_rpc_build.cpp
                        test_rpc_api.cpp test_rpc_metadata.cpp test_rpc_snippets.cpp)
target_link_libraries(mpcabi_rpc_tests PRIVATE mpcabi::rpc mpcabi::heap)
target_include_directories(mpcabi_rpc_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
if(WIN32)
    # Compiled without WIN32_LEAN_AND_MEAN and NOMINMAX, which this target never defines.
    target_sources(mpcabi_rpc_tests PRIVATE test_rpc_windows_h.cpp)
endif()

# Threads, callbacks and teardown of the rpc API, the target of the TSan run.
mpcabi_add_library_test(mpcabi_rpc_thread_tests rpc test_rpc_threads.cpp test_rpc_callbacks.cpp test_rpc_teardown.cpp)
target_link_libraries(mpcabi_rpc_thread_tests PRIVATE mpcabi::rpc)
target_include_directories(mpcabi_rpc_thread_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# Replaces the global operator new, so it has an executable of its own.
mpcabi_add_library_test(mpcabi_rpc_alloc_tests rpc test_rpc_alloc.cpp)
target_link_libraries(mpcabi_rpc_alloc_tests PRIVATE mpcabi::rpc)
target_include_directories(mpcabi_rpc_alloc_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# get<T, TSlot>() must fail to compile with its static_assert. The build runs while ctest runs, which on Windows may
# lack the compiler environment of the configure step, so the test carries it.
if(NOT CMAKE_CROSSCOMPILING)
    add_executable(mpcabi_rpc_tslot_removed EXCLUDE_FROM_ALL rpc_tslot_removed.cpp)
    target_link_libraries(mpcabi_rpc_tslot_removed PRIVATE mpcabi::rpc)
    # Kept out of compile_commands.json, whose files check-tidy lints.
    set_target_properties(mpcabi_rpc_tslot_removed PROPERTIES EXPORT_COMPILE_COMMANDS OFF)
    add_test(NAME mpcabi_rpc_tslot_tests
             COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target mpcabi_rpc_tslot_removed --config $<CONFIG>)
    set(MPCABI_BUILD_TEST_ENVIRONMENT "")
    if(WIN32)
        foreach(variable PATH INCLUDE LIB LIBPATH)
            if(DEFINED ENV{${variable}})
                string(REPLACE ";" "\;" value "$ENV{${variable}}")
                list(APPEND MPCABI_BUILD_TEST_ENVIRONMENT "${variable}=${value}")
            endif()
        endforeach()
    endif()
    mpcabi_label_tests(rpc mpcabi_rpc_tslot_tests)
    set_tests_properties(
        mpcabi_rpc_tslot_tests
        PROPERTIES PASS_REGULAR_EXPRESSION "TSlot was removed" ENVIRONMENT "${MPCABI_BUILD_TEST_ENVIRONMENT}")
endif()

set(MPCABI_HEAP_TEST_SOURCES test_heap.cpp test_heap_layout.cpp test_heap_mapping.cpp)
if(NOT WIN32)
    list(APPEND MPCABI_HEAP_TEST_SOURCES test_heap_posix.cpp)
endif()
# Its tests run only where the fault backend runs: exit code 77 (skipped) otherwise, a failure with
# MPCABI_REQUIRE_FAULT_BACKEND=1.
add_executable(mpcabi_heap_tests ${MPCABI_HEAP_TEST_SOURCES} ${MPCABI_TEST_PROCESS_SOURCE})
target_compile_features(mpcabi_heap_tests PRIVATE cxx_std_17)
target_link_libraries(mpcabi_heap_tests PRIVATE mpcabi_test_main mpcabi::heap)
mpcabi_apply_warnings(mpcabi_heap_tests)
mpcabi_apply_coverage(mpcabi_heap_tests)
add_test(NAME mpcabi_heap_tests COMMAND mpcabi_heap_tests)
mpcabi_label_tests(heap mpcabi_heap_tests)
set_tests_properties(mpcabi_heap_tests PROPERTIES SKIP_RETURN_CODE 77)
target_include_directories(mpcabi_heap_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(mpcabi_heap_tests PRIVATE "MPCABI_TEST_SYNC_CHILD=\"$<TARGET_FILE:mpcabi_sync_child>\"")
add_dependencies(mpcabi_heap_tests mpcabi_sync_child)
if(WIN32)
    target_compile_definitions(mpcabi_heap_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
if(WIN32)
    target_compile_definitions(
        mpcabi_heap_tests
        PRIVATE MPCABI_EXPECTED_FAULT_BACKEND=mpcabi::heap::FaultMappingBackend::WindowsVeh)
elseif(MPCABI_LINUX_FAULT_BACKEND STREQUAL "userfaultfd")
    target_compile_definitions(
        mpcabi_heap_tests
        PRIVATE MPCABI_EXPECTED_FAULT_BACKEND=mpcabi::heap::FaultMappingBackend::LinuxUserfaultfd)
else()
    target_compile_definitions(
        mpcabi_heap_tests
        PRIVATE MPCABI_EXPECTED_FAULT_BACKEND=mpcabi::heap::FaultMappingBackend::PosixSignal)
endif()

# The C file compiles the C API headers as C99 without extensions; MSVC compiles it as C.
mpcabi_add_library_test(mpcabi_c_abi_contract_tests c-abi test_c_abi_contract.cpp test_c_abi_contract_c99.c)
target_link_libraries(mpcabi_c_abi_contract_tests PRIVATE mpcabi::heap)
set_target_properties(mpcabi_c_abi_contract_tests PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)

mpcabi_add_library_test(mpcabi_negative_tests "rpc;heap;c-abi" test_negative.cpp)
target_link_libraries(mpcabi_negative_tests PRIVATE mpcabi::rpc mpcabi::heap)

# The example tests run the examples. Without MPCABI_BUILD_EXAMPLES they add them here, built only as dependencies.
if(NOT TARGET mpcabi_minimal_server)
    add_subdirectory(../examples/minimal ${PROJECT_BINARY_DIR}/examples/minimal EXCLUDE_FROM_ALL)
endif()
if(NOT TARGET mpcabi_tutorial_server)
    add_subdirectory(../examples/tutorial ${PROJECT_BINARY_DIR}/examples/tutorial EXCLUDE_FROM_ALL)
endif()
if(NOT TARGET mpcabi_heap_proxy_peer)
    add_subdirectory(../examples/heap_proxy ${PROJECT_BINARY_DIR}/examples/heap_proxy EXCLUDE_FROM_ALL)
endif()
if(NOT TARGET mpcabi_vector_math_remote_server)
    add_subdirectory(../examples/vector_math ${PROJECT_BINARY_DIR}/examples/vector_math EXCLUDE_FROM_ALL)
endif()
if(NOT TARGET mpcabi_c_facade)
    add_subdirectory(../examples/c_facade ${PROJECT_BINARY_DIR}/examples/c_facade EXCLUDE_FROM_ALL)
endif()

add_executable(mpcabi_heap_proxy_example_tests test_heap_proxy_example.cpp ${MPCABI_TEST_PROCESS_SOURCE}
                                               ${MPCABI_TEST_CLEANUP_SOURCE})
if(WIN32)
    target_compile_definitions(mpcabi_heap_proxy_example_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
target_compile_features(mpcabi_heap_proxy_example_tests PRIVATE cxx_std_17)
target_include_directories(mpcabi_heap_proxy_example_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
                                                                   ${PROJECT_SOURCE_DIR}/examples/heap_proxy)
target_link_libraries(mpcabi_heap_proxy_example_tests PRIVATE mpcabi_test_main mpcabi::rpc mpcabi::heap)
mpcabi_apply_warnings(mpcabi_heap_proxy_example_tests)
mpcabi_apply_coverage(mpcabi_heap_proxy_example_tests)
add_test(NAME mpcabi_heap_proxy_example_tests COMMAND mpcabi_heap_proxy_example_tests
                                                      $<TARGET_FILE:mpcabi_heap_proxy_peer>
                                                      ${PROJECT_SOURCE_DIR}/examples/heap_proxy/expected_output.txt)
add_dependencies(mpcabi_heap_proxy_example_tests mpcabi_heap_proxy_peer)
mpcabi_label_tests("rpc;heap;example;multiprocess" mpcabi_heap_proxy_example_tests)

# The minimal and tutorial pairs, each compared with its expected_output.txt.
add_executable(mpcabi_example_tests test_examples.cpp ${MPCABI_TEST_PROCESS_SOURCE} ${MPCABI_TEST_CLEANUP_SOURCE})
if(WIN32)
    target_compile_definitions(mpcabi_example_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
target_compile_features(mpcabi_example_tests PRIVATE cxx_std_17)
target_include_directories(mpcabi_example_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mpcabi_example_tests PRIVATE mpcabi_test_main)
# Its cleanup calls shm_unlink, which glibc before 2.34 keeps in librt, and it links no mpcabi target.
if(NOT WIN32 AND NOT MPCABI_SHM_OPEN_IN_LIBC)
    target_link_libraries(mpcabi_example_tests PRIVATE rt)
endif()
mpcabi_apply_warnings(mpcabi_example_tests)
mpcabi_apply_coverage(mpcabi_example_tests)
set(MPCABI_EXAMPLES_DIR ${PROJECT_SOURCE_DIR}/examples)
add_test(
    NAME mpcabi_example_tests
    COMMAND
        mpcabi_example_tests
        $<TARGET_FILE:mpcabi_minimal_server> $<TARGET_FILE:mpcabi_minimal_client>
        ${MPCABI_EXAMPLES_DIR}/minimal/expected_output.txt
        $<TARGET_FILE:mpcabi_tutorial_server> $<TARGET_FILE:mpcabi_tutorial_client>
        ${MPCABI_EXAMPLES_DIR}/tutorial/expected_output.txt)
add_dependencies(
    mpcabi_example_tests
    mpcabi_minimal_server
    mpcabi_minimal_client
    mpcabi_tutorial_server
    mpcabi_tutorial_client)
mpcabi_label_tests("example;multiprocess" mpcabi_example_tests)

set(MPCABI_VECTOR_MATH_EXAMPLE_SOURCES test_vector_math_example.cpp)
if(WIN32)
    list(APPEND MPCABI_VECTOR_MATH_EXAMPLE_SOURCES support/process_windows.cpp
         support/shared_memory_cleanup_windows.cpp)
else()
    list(APPEND MPCABI_VECTOR_MATH_EXAMPLE_SOURCES support/process_posix.cpp support/shared_memory_cleanup_posix.cpp)
endif()
add_executable(mpcabi_vector_math_example_tests ${MPCABI_VECTOR_MATH_EXAMPLE_SOURCES})
if(WIN32)
    target_compile_definitions(mpcabi_vector_math_example_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
target_compile_features(mpcabi_vector_math_example_tests PRIVATE cxx_std_17)
target_include_directories(
    mpcabi_vector_math_example_tests
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../examples/vector_math)
target_link_libraries(
    mpcabi_vector_math_example_tests
    PRIVATE
        mpcabi_test_main
        mpcabi_vector_math_remote_client
        mpcabi_vector_math_engine
        mpcabi::heap)
mpcabi_apply_warnings(mpcabi_vector_math_example_tests)
mpcabi_apply_coverage(mpcabi_vector_math_example_tests)
add_test(
    NAME mpcabi_vector_math_example_tests
    COMMAND
        mpcabi_vector_math_example_tests
        $<TARGET_FILE:mpcabi_vector_math_local_example>
        $<TARGET_FILE:mpcabi_vector_math_remote_client_example>
        $<TARGET_FILE:mpcabi_vector_math_remote_server>
        ${PROJECT_SOURCE_DIR}/examples/vector_math/expected_output.txt)
add_dependencies(
    mpcabi_vector_math_example_tests
    mpcabi_vector_math_local_example
    mpcabi_vector_math_remote_client_example
    mpcabi_vector_math_remote_server)
mpcabi_label_tests("rpc;heap;example;multiprocess" mpcabi_vector_math_example_tests)

# Each entry runs the server of the C facade and one caller on an endpoint of its own: the C client, the C loader,
# and facade.py with and without facade_close().
add_executable(mpcabi_c_facade_tests test_c_facade.cpp ${MPCABI_TEST_PROCESS_SOURCE} ${MPCABI_TEST_CLEANUP_SOURCE})
if(WIN32)
    target_compile_definitions(mpcabi_c_facade_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
target_compile_features(mpcabi_c_facade_tests PRIVATE cxx_std_17)
target_include_directories(mpcabi_c_facade_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mpcabi_c_facade_tests PRIVATE mpcabi::os)
mpcabi_apply_warnings(mpcabi_c_facade_tests)
mpcabi_apply_coverage(mpcabi_c_facade_tests)
add_dependencies(
    mpcabi_c_facade_tests
    mpcabi_c_facade
    mpcabi_c_facade_server
    mpcabi_c_facade_client
    mpcabi_c_facade_loader)
set(MPCABI_C_FACADE_TEST mpcabi_c_facade_tests $<TARGET_FILE:mpcabi_c_facade_server>)
add_test(NAME mpcabi_c_facade_client_tests COMMAND ${MPCABI_C_FACADE_TEST} $<TARGET_FILE:mpcabi_c_facade_client>)
add_test(
    NAME mpcabi_c_facade_loader_tests
    COMMAND ${MPCABI_C_FACADE_TEST} $<TARGET_FILE:mpcabi_c_facade_loader> $<TARGET_FILE:mpcabi_c_facade>)
mpcabi_label_tests("example;shared;multiprocess" mpcabi_c_facade_client_tests mpcabi_c_facade_loader_tests)

# Python runs through uv, which brings CPython 3.12. An interpreter cannot load the facade of a sanitizer build, whose
# runtime the executable must hold.
find_program(MPCABI_UV_EXECUTABLE uv HINTS "$ENV{HOME}/.local/bin" "$ENV{USERPROFILE}/.local/bin")
if(MPCABI_SANITIZE)
    message(STATUS "The Python tests are left out of builds with MPCABI_SANITIZE")
elseif(NOT MPCABI_UV_EXECUTABLE)
    if(MPCABI_REQUIRE_PYTHON_TEST)
        message(FATAL_ERROR "MPCABI_REQUIRE_PYTHON_TEST is ON, but uv was not found; set MPCABI_UV_EXECUTABLE")
    endif()
    message(STATUS "uv was not found, so the Python tests are left out; set MPCABI_UV_EXECUTABLE to add them")
else()
    set(MPCABI_C_FACADE_PYTHON
        ${MPCABI_UV_EXECUTABLE} run --no-project --managed-python --python 3.12 python
        ${PROJECT_SOURCE_DIR}/examples/c_facade/facade.py)
    if(BUILD_SHARED_LIBS)
        list(APPEND MPCABI_C_FACADE_PYTHON --mpcabi $<TARGET_FILE:mpcabi>)
    endif()
    add_test(
        NAME mpcabi_c_facade_python_tests
        COMMAND ${MPCABI_C_FACADE_TEST} ${MPCABI_C_FACADE_PYTHON} $<TARGET_FILE:mpcabi_c_facade>)
    add_test(
        NAME mpcabi_c_facade_python_exit_tests
        COMMAND ${MPCABI_C_FACADE_TEST} ${MPCABI_C_FACADE_PYTHON} --no-close $<TARGET_FILE:mpcabi_c_facade>)
    mpcabi_label_tests("example;shared;multiprocess;python" mpcabi_c_facade_python_tests
                       mpcabi_c_facade_python_exit_tests)
endif()

# The code that pages and headers show, in tests/docs: C++ in one executable, C built as C99. The C++ snippets open
# heaps, so they carry the heap label, which the tsan preset leaves out.
mpcabi_add_library_test(mpcabi_doc_snippet_tests "docs;heap" docs/callbacks.cpp docs/defaults.cpp docs/migration.cpp
                        docs/pass_buffers.cpp docs/permissions.cpp docs/sharp_bits.cpp)
target_link_libraries(mpcabi_doc_snippet_tests PRIVATE mpcabi::rpc mpcabi::heap)
add_executable(mpcabi_doc_c_snippet_tests docs/c_api.c)
target_link_libraries(mpcabi_doc_c_snippet_tests PRIVATE mpcabi::heap)
set_target_properties(mpcabi_doc_c_snippet_tests PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
# getpid() for a heap name of its own, which strict C99 hides.
if(NOT WIN32)
    target_compile_definitions(mpcabi_doc_c_snippet_tests PRIVATE _POSIX_C_SOURCE=200809L)
endif()
# The executable holds the sanitizer runtime, and only a C++ link brings the parts that mpcabi's C++ code needs.
if(MPCABI_SANITIZE)
    set_target_properties(mpcabi_doc_c_snippet_tests PROPERTIES LINKER_LANGUAGE CXX)
endif()
mpcabi_apply_warnings(mpcabi_doc_c_snippet_tests)
mpcabi_apply_coverage(mpcabi_doc_c_snippet_tests)
add_test(NAME mpcabi_doc_c_snippet_tests COMMAND mpcabi_doc_c_snippet_tests)
mpcabi_label_tests(docs mpcabi_doc_c_snippet_tests)

# scripts/check_docs.py, through the uv found for the Python tests.
if(MPCABI_UV_EXECUTABLE)
    add_test(NAME mpcabi_docs_check COMMAND ${MPCABI_UV_EXECUTABLE} run ${PROJECT_SOURCE_DIR}/scripts/check_docs.py)
    mpcabi_label_tests(docs mpcabi_docs_check)
    message(STATUS "mpcabi_docs_check is registered")
else()
    message(STATUS "uv was not found, so mpcabi_docs_check is left out; set MPCABI_UV_EXECUTABLE to add it")
endif()

# The rpc API across modules, which needs mpcabi shared.
if(BUILD_SHARED_LIBS)
    add_subdirectory(shared_library)
endif()

add_executable(mpcabi_multiprocess_peer multiprocess_peer.cpp)
target_link_libraries(mpcabi_multiprocess_peer PRIVATE mpcabi::rpc mpcabi::heap)
mpcabi_apply_warnings(mpcabi_multiprocess_peer)
mpcabi_apply_coverage(mpcabi_multiprocess_peer)

set(MPCABI_MULTIPROCESS_SOURCES test_multiprocess.cpp)
if(WIN32)
    list(APPEND MPCABI_MULTIPROCESS_SOURCES support/process_windows.cpp support/shared_memory_cleanup_windows.cpp)
else()
    list(APPEND MPCABI_MULTIPROCESS_SOURCES support/process_posix.cpp support/shared_memory_cleanup_posix.cpp)
endif()
add_executable(mpcabi_multiprocess_tests ${MPCABI_MULTIPROCESS_SOURCES})
if(WIN32)
    target_compile_definitions(mpcabi_multiprocess_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
target_compile_features(mpcabi_multiprocess_tests PRIVATE cxx_std_17)
target_include_directories(mpcabi_multiprocess_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mpcabi_multiprocess_tests PRIVATE mpcabi_test_main mpcabi::heap)
mpcabi_apply_warnings(mpcabi_multiprocess_tests)
mpcabi_apply_coverage(mpcabi_multiprocess_tests)
add_test(NAME mpcabi_multiprocess_tests COMMAND mpcabi_multiprocess_tests $<TARGET_FILE:mpcabi_multiprocess_peer>)
add_dependencies(mpcabi_multiprocess_tests mpcabi_multiprocess_peer)
mpcabi_label_tests("rpc;heap;multiprocess" mpcabi_multiprocess_tests)

# Configuration tests: a conflicting MPCABI_* definition must stop compilation, and an mpcabi configured with
# MPCABI_MAX_FUNCTION_COUNT=8 must hand that value to an installed-package consumer. Both build code while ctest runs,
# so they are skipped when cross-compiling.
if(NOT CMAKE_CROSSCOMPILING)
    add_executable(mpcabi_config_mismatch EXCLUDE_FROM_ALL config/mismatch.cpp)
    math(EXPR MPCABI_MISMATCHED_FUNCTION_COUNT "${MPCABI_MAX_FUNCTION_COUNT} + 1")
    target_compile_definitions(mpcabi_config_mismatch PRIVATE MPCABI_MAX_FUNCTION_COUNT=${MPCABI_MISMATCHED_FUNCTION_COUNT})
    target_link_libraries(mpcabi_config_mismatch PRIVATE mpcabi::os)
    # Kept out of compile_commands.json, whose files check-tidy lints.
    set_target_properties(mpcabi_config_mismatch PROPERTIES EXPORT_COMPILE_COMMANDS OFF)
    add_test(
        NAME mpcabi_config_mismatch_tests
        COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target mpcabi_config_mismatch --config $<CONFIG>)
    mpcabi_label_tests(config mpcabi_config_mismatch_tests)
    set_tests_properties(
        mpcabi_config_mismatch_tests
        PROPERTIES PASS_REGULAR_EXPRESSION "MPCABI_MAX_FUNCTION_COUNT differs from the value mpcabi was built with")

    # ctest may run outside the compiler environment the build was configured in (MSVC); record it for the nested
    # configure.
    set(MPCABI_CONFIG_TEST_ENV_FILE "${CMAKE_CURRENT_BINARY_DIR}/config_test_env.cmake")
    set(MPCABI_CONFIG_TEST_ENV "")
    if(WIN32)
        foreach(variable PATH INCLUDE LIB LIBPATH)
            if(DEFINED ENV{${variable}})
                string(APPEND MPCABI_CONFIG_TEST_ENV "set(ENV{${variable}} [==[$ENV{${variable}}]==])\n")
            endif()
        endforeach()
    endif()
    file(WRITE "${MPCABI_CONFIG_TEST_ENV_FILE}" "${MPCABI_CONFIG_TEST_ENV}")
    add_test(
        NAME mpcabi_config_consumer_tests
        COMMAND
            ${CMAKE_COMMAND}
            -DMPCABI_SOURCE_DIR=${PROJECT_SOURCE_DIR}
            -DCONSUMER_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/config/consumer
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/cfg8
            -DGENERATOR=${CMAKE_GENERATOR}
            -DGENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}
            -DBUILD_TYPE=$<IF:$<BOOL:$<CONFIG>>,$<CONFIG>,Debug>
            -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
            -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
            -DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}
            -DFAULT_BACKEND=${MPCABI_LINUX_FAULT_BACKEND}
            -DBUILD_SHARED_LIBS=$<BOOL:${BUILD_SHARED_LIBS}>
            -DENV_FILE=${MPCABI_CONFIG_TEST_ENV_FILE}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/config/run_consumer.cmake)
    mpcabi_label_tests(config mpcabi_config_consumer_tests)
endif()

# Which find_package(mpcabi <version>) requests the installed package version file accepts.
if(MPCABI_INSTALL)
    add_test(
        NAME mpcabi_package_version_tests
        COMMAND
            ${CMAKE_COMMAND} -DVERSION=${PROJECT_VERSION} -DVERSION_FILE=${PROJECT_BINARY_DIR}/mpcabiConfigVersion.cmake
            -P ${CMAKE_CURRENT_SOURCE_DIR}/config/version_policy.cmake)
    mpcabi_label_tests(config mpcabi_package_version_tests)
endif()

# Transport. The allocation test replaces the global operator new, so it has an executable of its own.
add_executable(mpcabi_transport_tests test_transport.cpp test_transport_objects.cpp test_transport_connect.cpp
                                      test_transport_calls.cpp test_transport_validation.cpp)
add_executable(mpcabi_transport_alloc_tests test_transport_alloc.cpp)
foreach(target mpcabi_transport_tests mpcabi_transport_alloc_tests)
    target_sources(${target} PRIVATE support/test_prepare.cpp)
    target_compile_features(${target} PRIVATE cxx_std_17)
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(${target} PRIVATE mpcabi_test_main mpcabi::rpc)
    if(WIN32)
        target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    endif()
    mpcabi_apply_warnings(${target})
    mpcabi_apply_coverage(${target})
    add_test(NAME ${target} COMMAND ${target})
    mpcabi_label_tests("rpc;transport" ${target})
endforeach()

# The multiprocess cases run mpcabi_transport_peer, whose path is their only argument.
add_executable(mpcabi_transport_peer transport_peer.cpp)
set(MPCABI_TRANSPORT_MULTIPROCESS_SOURCES test_transport_multiprocess.cpp)
if(WIN32)
    list(APPEND MPCABI_TRANSPORT_MULTIPROCESS_SOURCES support/process_windows.cpp
         support/shared_memory_cleanup_windows.cpp)
else()
    list(APPEND MPCABI_TRANSPORT_MULTIPROCESS_SOURCES support/process_posix.cpp support/shared_memory_cleanup_posix.cpp)
endif()
add_executable(mpcabi_transport_multiprocess_tests ${MPCABI_TRANSPORT_MULTIPROCESS_SOURCES})
target_link_libraries(mpcabi_transport_peer PRIVATE mpcabi::rpc)
target_link_libraries(mpcabi_transport_multiprocess_tests PRIVATE mpcabi_test_main mpcabi::rpc)
foreach(target mpcabi_transport_peer mpcabi_transport_multiprocess_tests)
    target_compile_features(${target} PRIVATE cxx_std_17)
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    if(WIN32)
        target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    endif()
    mpcabi_apply_warnings(${target})
    mpcabi_apply_coverage(${target})
endforeach()
add_test(NAME mpcabi_transport_multiprocess_tests
         COMMAND mpcabi_transport_multiprocess_tests $<TARGET_FILE:mpcabi_transport_peer>)
add_dependencies(mpcabi_transport_multiprocess_tests mpcabi_transport_peer)
mpcabi_label_tests("rpc;transport;multiprocess" mpcabi_transport_multiprocess_tests)

# Heap fault mapping, multiprocess heap and C API tests.

# Child process of the multiprocess heap tests: opens, reads and frees in a heap the test process owns.
add_executable(mpcabi_heap_peer test_heap_peer.cpp)
target_compile_features(mpcabi_heap_peer PRIVATE cxx_std_17)
target_include_directories(mpcabi_heap_peer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mpcabi_heap_peer PRIVATE mpcabi::heap)
if(WIN32)
    target_compile_definitions(mpcabi_heap_peer PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
mpcabi_apply_warnings(mpcabi_heap_peer)
mpcabi_apply_coverage(mpcabi_heap_peer)

# One executable, two ctest entries: the crash entry runs only suite MultiprocessFaultCrash, whose peers die on
# purpose (it exits 77 in sanitizer builds); the other entry runs every other suite. Both exit 77 without the fault
# backend, and fail instead with MPCABI_REQUIRE_FAULT_BACKEND=1.
add_executable(mpcabi_heap_multiprocess_tests test_heap_multiprocess.cpp ${MPCABI_TEST_PROCESS_SOURCE}
                                              ${MPCABI_TEST_CLEANUP_SOURCE})
target_compile_features(mpcabi_heap_multiprocess_tests PRIVATE cxx_std_17)
target_include_directories(mpcabi_heap_multiprocess_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mpcabi_heap_multiprocess_tests PRIVATE mpcabi_test_main mpcabi::heap)
if(WIN32)
    target_compile_definitions(mpcabi_heap_multiprocess_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
add_dependencies(mpcabi_heap_multiprocess_tests mpcabi_heap_peer mpcabi_sync_child)
mpcabi_apply_warnings(mpcabi_heap_multiprocess_tests)
mpcabi_apply_coverage(mpcabi_heap_multiprocess_tests)
add_test(
    NAME mpcabi_heap_multiprocess_tests
    COMMAND mpcabi_heap_multiprocess_tests $<TARGET_FILE:mpcabi_heap_peer> $<TARGET_FILE:mpcabi_sync_child>)
add_test(
    NAME mpcabi_heap_crash_tests
    COMMAND mpcabi_heap_multiprocess_tests $<TARGET_FILE:mpcabi_heap_peer> $<TARGET_FILE:mpcabi_sync_child> crash)
mpcabi_label_tests("heap;multiprocess" mpcabi_heap_multiprocess_tests mpcabi_heap_crash_tests)
set_tests_properties(mpcabi_heap_multiprocess_tests mpcabi_heap_crash_tests PROPERTIES SKIP_RETURN_CODE 77)
