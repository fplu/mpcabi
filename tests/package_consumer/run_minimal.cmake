# Starts the server and the client of examples/minimal at once on an endpoint of their own; both must exit with 0
# and the client must print expected_output.txt.
#   cmake -DSERVER=<server> -DCLIENT=<client> -DEXPECTED=<expected_output.txt> -P run_minimal.cmake
string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef suffix)
set(endpoint "mpcabi_consumer_minimal_${suffix}")
# The commands of one execute_process run at the same time; the client waits for the server's listener.
execute_process(
    COMMAND "${SERVER}" "${endpoint}"
    COMMAND "${CLIENT}" "${endpoint}"
    RESULTS_VARIABLE results
    OUTPUT_VARIABLE output
    ERROR_VARIABLE errors
    TIMEOUT 60)
file(READ "${EXPECTED}" expected)
# Windows writes CRLF to redirected output.
string(REPLACE "\r\n" "\n" output "${output}")
string(REPLACE "\r\n" "\n" expected "${expected}")
if(NOT results STREQUAL "0;0" OR NOT output STREQUAL expected)
    message(FATAL_ERROR "server and client exited with '${results}'; the client printed '${output}' instead of "
                        "'${expected}'; standard error: ${errors}")
endif()
