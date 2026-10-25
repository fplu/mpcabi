# StopSignals, which stops the servers of vector_math and heap_proxy on request, on Ctrl+C and on SIGTERM.
add_library(mpcabi_example_stop_signals STATIC stop_signals.cpp)
target_include_directories(mpcabi_example_stop_signals PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mpcabi_example_stop_signals PUBLIC mpcabi::rpc)
target_compile_features(mpcabi_example_stop_signals PUBLIC cxx_std_17)
mpcabi_apply_warnings(mpcabi_example_stop_signals)
mpcabi_apply_coverage(mpcabi_example_stop_signals)
