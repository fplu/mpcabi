# Verifies that clang-format would not modify the project source files.
if(NOT DEFINED CLANG_FORMAT_EXECUTABLE OR CLANG_FORMAT_EXECUTABLE STREQUAL "")
    message(FATAL_ERROR "clang-format executable was not found")
endif()
if(NOT DEFINED MPCABI_FORMAT_FILE_LIST OR NOT EXISTS "${MPCABI_FORMAT_FILE_LIST}")
    message(FATAL_ERROR "format file list was not generated")
endif()
file(STRINGS "${MPCABI_FORMAT_FILE_LIST}" format_files)
set(changed_files "")
foreach(file IN LISTS format_files)
    if(NOT file STREQUAL "")
        execute_process(
            COMMAND "${CLANG_FORMAT_EXECUTABLE}" --dry-run --Werror "${file}"
            RESULT_VARIABLE result
            OUTPUT_QUIET
            ERROR_QUIET)
        if(NOT result EQUAL 0)
            list(APPEND changed_files "${file}")
        endif()
    endif()
endforeach()
if(changed_files)
    string(REPLACE ";" "\n" changed_files_text "${changed_files}")
    message(FATAL_ERROR "clang-format check failed for:\n${changed_files_text}")
endif()
