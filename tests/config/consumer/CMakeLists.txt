cmake_minimum_required(VERSION 3.20)
project(mpcabi_config_consumer LANGUAGES CXX)

find_package(mpcabi CONFIG REQUIRED)

add_executable(mpcabi_config_consumer main.cpp)
target_compile_features(mpcabi_config_consumer PRIVATE cxx_std_17)
target_link_libraries(mpcabi_config_consumer PRIVATE mpcabi::rpc mpcabi::heap)
