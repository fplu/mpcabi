# One executable in three roles: a shared heap's owner, a proxy that serves measure_texts(), and the proxy's client.
if(NOT TARGET mpcabi_example_stop_signals)
    add_subdirectory(../common ${CMAKE_CURRENT_BINARY_DIR}/common)
endif()

add_executable(mpcabi_heap_proxy_peer peer.cpp)
target_include_directories(mpcabi_heap_proxy_peer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mpcabi_heap_proxy_peer PRIVATE mpcabi_example_stop_signals mpcabi::rpc mpcabi::heap)
mpcabi_apply_warnings(mpcabi_heap_proxy_peer)
mpcabi_apply_coverage(mpcabi_heap_proxy_peer)
