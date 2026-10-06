# Runs clang-format on the project source files.
if(NOT DEFINED CLANG_FORMAT_EXECUTABLE OR CLANG_FORMAT_EXECUTABLE STREQUAL "")
    message(FATAL_ERROR "clang-format executable was not found")
endif()
if(NOT DEFINED MPCABI_FORMAT_FILE_LIST OR NOT EXISTS "${MPCABI_FORMAT_FILE_LIST}")
    message(FATAL_ERROR "format file list was not generated")
endif()
file(STRINGS "${MPCABI_FORMAT_FILE_LIST}" format_files)
foreach(file IN LISTS format_files)
    if(NOT file STREQUAL "")
        execute_process(
            COMMAND "${CLANG_FORMAT_EXECUTABLE}" -i "${file}"
            RESULT_VARIABLE result)
        if(NOT result EQUAL 0)
            message(FATAL_ERROR "clang-format failed for ${file}")
        endif()
    endif()
endforeach()
