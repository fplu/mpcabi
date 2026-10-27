# The tutorial of docs/getting-started.md: the minimal pair plus a copied array, a buffer filled by the server, an
# array in a shared heap and a callback. Configured on its own, it finds an installed mpcabi.
cmake_minimum_required(VERSION 3.25)
project(mpcabi_tutorial LANGUAGES CXX)

add_executable(mpcabi_tutorial_server server.cpp)
add_executable(mpcabi_tutorial_client client.cpp)
if(NOT TARGET mpcabi::rpc) # mpcabi's own build defines it
    find_package(mpcabi 0.1 CONFIG REQUIRED)
endif()
target_link_libraries(mpcabi_tutorial_server PRIVATE mpcabi::rpc)
target_link_libraries(mpcabi_tutorial_client PRIVATE mpcabi::rpc)

if(COMMAND mpcabi_apply_warnings)
    foreach(target mpcabi_tutorial_server mpcabi_tutorial_client)
        mpcabi_apply_warnings(${target})
        mpcabi_apply_coverage(${target})
    endforeach()
endif()
