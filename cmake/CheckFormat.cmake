# Fails when clang-format 18.1.8 would change a file of MPCABI_FORMAT_FILE_LIST, and prints what it would change.
# cmake -DCLANG_FORMAT_EXECUTABLE=<path> -DMPCABI_FORMAT_FILE_LIST=<file> -P CheckFormat.cmake
cmake_minimum_required(VERSION 3.25)

if(NOT CLANG_FORMAT_EXECUTABLE)
    message(FATAL_ERROR "clang-format was not found; set CLANG_FORMAT_EXECUTABLE")
endif()
# Each version formats a little differently.
execute_process(COMMAND "${CLANG_FORMAT_EXECUTABLE}" --version OUTPUT_VARIABLE version OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT version MATCHES "clang-format version 18\\.1\\.8")
    message(FATAL_ERROR "check-format needs clang-format 18.1.8 (uv tool install clang-format==18.1.8); "
                        "${CLANG_FORMAT_EXECUTABLE} reports '${version}'")
endif()

file(STRINGS "${MPCABI_FORMAT_FILE_LIST}" files)
list(REMOVE_ITEM files "")
set(failed "")
foreach(file IN LISTS files)
    execute_process(COMMAND "${CLANG_FORMAT_EXECUTABLE}" --dry-run --Werror "${file}" RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        list(APPEND failed "${file}")
    endif()
endforeach()
if(failed)
    list(LENGTH failed count)
    list(JOIN failed "\n" failed)
    message(FATAL_ERROR "clang-format would change ${count} files:\n${failed}")
endif()
