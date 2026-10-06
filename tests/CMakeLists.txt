if(MPCABI_FORCE_GTEST_SHIM)
    add_library(mpcabi_gtest_shim gtest_shim/gtest_main.cpp)
    target_include_directories(mpcabi_gtest_shim PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/gtest_shim)
    mpcabi_apply_warnings(mpcabi_gtest_shim)
    mpcabi_apply_coverage(mpcabi_gtest_shim)
    add_library(GTest::gtest_main ALIAS mpcabi_gtest_shim)
    add_library(mpcabi_gtest_no_main INTERFACE)
    target_include_directories(mpcabi_gtest_no_main INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/gtest_shim)
else()
    find_package(GTest QUIET)
    if(NOT GTest_FOUND)
        add_library(mpcabi_gtest_shim gtest_shim/gtest_main.cpp)
        target_include_directories(mpcabi_gtest_shim PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/gtest_shim)
        mpcabi_apply_warnings(mpcabi_gtest_shim)
        mpcabi_apply_coverage(mpcabi_gtest_shim)
        add_library(GTest::gtest_main ALIAS mpcabi_gtest_shim)
        add_library(mpcabi_gtest_no_main INTERFACE)
        target_include_directories(mpcabi_gtest_no_main INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/gtest_shim)
    else()
        add_library(mpcabi_gtest_no_main INTERFACE)
        target_link_libraries(mpcabi_gtest_no_main INTERFACE GTest::gtest)
    endif()
endif()

function(mpcabi_add_library_test target label)
    add_executable(${target} ${ARGN})
    target_compile_features(${target} PRIVATE cxx_std_17)
    target_link_libraries(${target} PRIVATE GTest::gtest_main)
    mpcabi_apply_warnings(${target})
    mpcabi_apply_coverage(${target})
    add_test(NAME ${target} COMMAND ${target})
    set_tests_properties(${target} PROPERTIES LABELS ${label})
endfunction()

mpcabi_add_library_test(mpcabi_os_tests os test_os.cpp)
target_link_libraries(mpcabi_os_tests PRIVATE mpcabi::os)

mpcabi_add_library_test(mpcabi_thread_tests thread test_thread.cpp)
target_link_libraries(mpcabi_thread_tests PRIVATE mpcabi::thread)

mpcabi_add_library_test(mpcabi_rpc_tests rpc test_stack.cpp test_registry.cpp test_rpc.cpp)
target_link_libraries(mpcabi_rpc_tests PRIVATE mpcabi::rpc)

set(MPCABI_HEAP_TEST_SOURCES test_heap.cpp)
if(NOT WIN32)
    list(APPEND MPCABI_HEAP_TEST_SOURCES test_heap_posix.cpp)
endif()
mpcabi_add_library_test(mpcabi_heap_tests heap ${MPCABI_HEAP_TEST_SOURCES})
target_link_libraries(mpcabi_heap_tests PRIVATE mpcabi::heap)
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

mpcabi_add_library_test(mpcabi_c_abi_contract_tests c-abi test_c_abi_contract.cpp)
target_link_libraries(mpcabi_c_abi_contract_tests PRIVATE mpcabi::heap)

mpcabi_add_library_test(mpcabi_negative_tests "rpc;heap;c-abi" test_negative.cpp)
target_link_libraries(mpcabi_negative_tests PRIVATE mpcabi::rpc mpcabi::heap)

set(MPCABI_README_PEER_SOURCES ../examples/readme/peer.cpp)
if(WIN32)
    list(APPEND MPCABI_README_PEER_SOURCES ../examples/readme/process_setup_windows.cpp)
else()
    list(APPEND MPCABI_README_PEER_SOURCES ../examples/readme/process_setup_posix.cpp)
endif()
add_executable(mpcabi_readme_peer ${MPCABI_README_PEER_SOURCES})
target_include_directories(mpcabi_readme_peer PRIVATE ../examples/readme)
target_link_libraries(mpcabi_readme_peer PRIVATE mpcabi::rpc mpcabi::heap)
mpcabi_apply_warnings(mpcabi_readme_peer)
mpcabi_apply_coverage(mpcabi_readme_peer)

set(MPCABI_README_EXAMPLE_SOURCES test_readme_example.cpp)
if(WIN32)
    list(APPEND MPCABI_README_EXAMPLE_SOURCES support/process_windows.cpp)
else()
    list(APPEND MPCABI_README_EXAMPLE_SOURCES support/process_posix.cpp)
endif()
add_executable(mpcabi_readme_example_tests ${MPCABI_README_EXAMPLE_SOURCES})
if(WIN32)
    target_compile_definitions(mpcabi_readme_example_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
target_compile_features(mpcabi_readme_example_tests PRIVATE cxx_std_17)
target_include_directories(mpcabi_readme_example_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mpcabi_readme_example_tests PRIVATE mpcabi_gtest_no_main mpcabi::heap)
mpcabi_apply_warnings(mpcabi_readme_example_tests)
mpcabi_apply_coverage(mpcabi_readme_example_tests)
add_test(NAME mpcabi_readme_example_tests COMMAND mpcabi_readme_example_tests $<TARGET_FILE:mpcabi_readme_peer>)
set_tests_properties(mpcabi_readme_example_tests PROPERTIES LABELS "rpc;heap;example;multiprocess" TIMEOUT 60)


set(MPCABI_VECTOR_MATH_EXAMPLE_SOURCES test_vector_math_example.cpp)
if(WIN32)
    list(APPEND MPCABI_VECTOR_MATH_EXAMPLE_SOURCES support/process_windows.cpp)
else()
    list(APPEND MPCABI_VECTOR_MATH_EXAMPLE_SOURCES support/process_posix.cpp)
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
        mpcabi_gtest_no_main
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
        $<TARGET_FILE:mpcabi_vector_math_remote_server>)
set_tests_properties(mpcabi_vector_math_example_tests PROPERTIES LABELS "rpc;heap;example;multiprocess" TIMEOUT 60)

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
target_link_libraries(mpcabi_multiprocess_tests PRIVATE mpcabi_gtest_no_main mpcabi::heap)
mpcabi_apply_warnings(mpcabi_multiprocess_tests)
mpcabi_apply_coverage(mpcabi_multiprocess_tests)
add_test(NAME mpcabi_multiprocess_tests COMMAND mpcabi_multiprocess_tests $<TARGET_FILE:mpcabi_multiprocess_peer>)
set_tests_properties(mpcabi_multiprocess_tests PROPERTIES LABELS "rpc;heap;multiprocess" TIMEOUT 60)
