# facade.h: a C API over mpcabi::rpc::Client in the shared library mpcabi_c_facade, with mpcabi static or shared. Its
# server; client.c, linked to it; loader.c, which loads it at run time; facade.py, which calls it through ctypes.
# Configured on its own, it finds an installed mpcabi.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.25)
    project(mpcabi_c_facade LANGUAGES C CXX)
    find_package(mpcabi 0.1 CONFIG REQUIRED COMPONENTS rpc)
endif()

#! [exports]
add_library(mpcabi_c_facade SHARED facade.cpp)
target_include_directories(mpcabi_c_facade PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mpcabi_c_facade PRIVATE mpcabi::rpc)
# Only the facade_* functions leave the library, also when it holds a static mpcabi.
set_target_properties(
    mpcabi_c_facade
    PROPERTIES DEFINE_SYMBOL MPCABI_FACADE_BUILDING CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
#! [exports]

add_executable(mpcabi_c_facade_server server.cpp)
target_link_libraries(mpcabi_c_facade_server PRIVATE mpcabi::rpc)

add_executable(mpcabi_c_facade_client client.c)
target_link_libraries(mpcabi_c_facade_client PRIVATE mpcabi_c_facade)

add_executable(mpcabi_c_facade_loader loader.c)
target_include_directories(mpcabi_c_facade_loader PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mpcabi_c_facade_loader PRIVATE ${CMAKE_DL_LIBS})
set_target_properties(
    mpcabi_c_facade_client mpcabi_c_facade_loader
    PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
# The executable holds the sanitizer runtime, and only a C++ link brings the parts that the facade's C++ code needs.
if(MPCABI_SANITIZE)
    set_target_properties(mpcabi_c_facade_client mpcabi_c_facade_loader PROPERTIES LINKER_LANGUAGE CXX)
endif()

if(COMMAND mpcabi_apply_warnings)
    foreach(target mpcabi_c_facade mpcabi_c_facade_server mpcabi_c_facade_client mpcabi_c_facade_loader)
        mpcabi_apply_warnings(${target})
        mpcabi_apply_coverage(${target})
    endforeach()
endif()
