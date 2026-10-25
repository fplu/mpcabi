# The test executable owns the Clients and Servers, and the plugin, a shared library of its own, holds a
# callback handler, trampolines and a stub set. mpcabi_shared_library_peer serves the first two cases.
add_library(mpcabi_shared_library_plugin SHARED plugin.cpp)
target_link_libraries(mpcabi_shared_library_plugin PUBLIC mpcabi::rpc)
set_target_properties(
    mpcabi_shared_library_plugin
    PROPERTIES DEFINE_SYMBOL MPCABI_PLUGIN_BUILDING CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

add_executable(mpcabi_shared_library_peer peer.cpp)
target_link_libraries(mpcabi_shared_library_peer PRIVATE mpcabi::rpc)

add_executable(mpcabi_shared_library_tests test_shared_library.cpp ../${MPCABI_TEST_PROCESS_SOURCE}
                                           ../${MPCABI_TEST_CLEANUP_SOURCE})
if(WIN32)
    target_compile_definitions(mpcabi_shared_library_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
target_compile_features(mpcabi_shared_library_tests PRIVATE cxx_std_17)
target_include_directories(mpcabi_shared_library_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(mpcabi_shared_library_tests PRIVATE mpcabi_test_main mpcabi_shared_library_plugin)
add_dependencies(mpcabi_shared_library_tests mpcabi_shared_library_peer)
foreach(target mpcabi_shared_library_plugin mpcabi_shared_library_peer mpcabi_shared_library_tests)
    mpcabi_apply_warnings(${target})
    mpcabi_apply_coverage(${target})
endforeach()
add_test(NAME mpcabi_shared_library_tests
         COMMAND mpcabi_shared_library_tests $<TARGET_FILE:mpcabi_shared_library_peer>)
mpcabi_label_tests("rpc;shared;multiprocess" mpcabi_shared_library_tests)
