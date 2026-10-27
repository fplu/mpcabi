cmake_minimum_required(VERSION 3.20)
project(mpcabi_config_consumer LANGUAGES CXX)

add_executable(mpcabi_config_consumer main.cpp)
target_compile_features(mpcabi_config_consumer PRIVATE cxx_std_17)
#! [find-package]
find_package(mpcabi 0.1 CONFIG REQUIRED)
target_link_libraries(mpcabi_config_consumer PRIVATE mpcabi::rpc)
#! [find-package]
