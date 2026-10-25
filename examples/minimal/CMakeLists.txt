# A server that serves add and stop, and a client that calls them. Configured on its own, it finds an installed mpcabi.
cmake_minimum_required(VERSION 3.25)
project(mpcabi_minimal LANGUAGES CXX)

add_executable(mpcabi_minimal_server server.cpp)
add_executable(mpcabi_minimal_client client.cpp)
#! [find-package]
if(NOT TARGET mpcabi::rpc) # mpcabi's own build defines it
    find_package(mpcabi 0.1 CONFIG REQUIRED)
endif()
target_link_libraries(mpcabi_minimal_server PRIVATE mpcabi::rpc)
target_link_libraries(mpcabi_minimal_client PRIVATE mpcabi::rpc)
#! [find-package]

if(COMMAND mpcabi_apply_warnings)
    foreach(target mpcabi_minimal_server mpcabi_minimal_client)
        mpcabi_apply_warnings(${target})
        mpcabi_apply_coverage(${target})
    endforeach()
endif()
