# The version lives in include/mpcabi/version.hpp. Included before project(), this file sets MPCABI_VERSION and
# fails when the macros there disagree. As a script it also checks the examples and CHANGELOG.md:
#   cmake [-DMPCABI_RELEASE_TAG=vX.Y.Z] -P cmake/CheckVersion.cmake
# A find_package(mpcabi X.Y ...) in examples/*/CMakeLists.txt and tests/config/consumer/CMakeLists.txt, and the
# mpcabi>=X.Y of tests/package_consumer/CMakeLists.txt, must ask for this major.minor. Without a tag, the first "## "
# heading must be Unreleased, bracketed or not, or "[X.Y.Z] - YYYY-MM-DD" of this version. With a tag, the tag must be
# v<version> and the newest "## [X.Y.Z] - YYYY-MM-DD" heading must name it.
cmake_policy(VERSION 3.25)

function(mpcabi_read_version)
    cmake_path(SET header NORMALIZE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../include/mpcabi/version.hpp")
    file(STRINGS "${header}" lines REGEX "^#define MPCABI_VERSION_")
    foreach(part MAJOR MINOR PATCH STRING NUMBER)
        if(NOT lines MATCHES "#define MPCABI_VERSION_${part} ([^;]+)")
            message(FATAL_ERROR "${header} does not define MPCABI_VERSION_${part}")
        endif()
        set(${part} "${CMAKE_MATCH_1}")
    endforeach()
    set(version "${MAJOR}.${MINOR}.${PATCH}")
    if(NOT version MATCHES "^(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)$")
        message(FATAL_ERROR "${header}: MPCABI_VERSION_MAJOR, _MINOR and _PATCH must be decimal numbers")
    endif()
    math(EXPR expected_number "(${MAJOR} << 16) | (${MINOR} << 8) | ${PATCH}")
    string(REGEX REPLACE "U$" "" number "${NUMBER}")
    math(EXPR number "${number}")
    if(NOT STRING STREQUAL "\"${version}\"" OR NOT number EQUAL expected_number)
        message(FATAL_ERROR "${header}: MPCABI_VERSION_STRING ${STRING} and MPCABI_VERSION_NUMBER ${NUMBER} do not "
                            "match ${version}")
    endif()
    set(MPCABI_VERSION "${version}" PARENT_SCOPE)
endfunction()

mpcabi_read_version()
if(NOT CMAKE_SCRIPT_MODE_FILE)
    return()
endif()

string(REGEX MATCH "^[0-9]+\\.[0-9]+" major_minor "${MPCABI_VERSION}")
string(REPLACE "." "\\." major_minor_regex "${major_minor}")
cmake_path(SET examples_dir NORMALIZE "${CMAKE_CURRENT_LIST_DIR}/../examples")
file(GLOB examples "${examples_dir}/*/CMakeLists.txt")
list(APPEND examples "${CMAKE_CURRENT_LIST_DIR}/../tests/config/consumer/CMakeLists.txt"
     "${CMAKE_CURRENT_LIST_DIR}/../tests/package_consumer/CMakeLists.txt")
foreach(example IN LISTS examples)
    file(STRINGS "${example}" requests REGEX "find_package\\(mpcabi [0-9]|mpcabi>=[0-9]")
    foreach(request IN LISTS requests)
        string(STRIP "${request}" request)
        if(NOT request MATCHES "(find_package\\(mpcabi |mpcabi>=)${major_minor_regex}[^0-9]")
            message(FATAL_ERROR "${example}: '${request}' does not ask for mpcabi ${major_minor}")
        endif()
    endforeach()
endforeach()

set(date "[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]")
string(REPLACE "." "\\." escaped "${MPCABI_VERSION}")
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/../CHANGELOG.md" headings REGEX "^## ")
if(MPCABI_RELEASE_TAG)
    list(FILTER headings INCLUDE REGEX "^## \\[[0-9]+\\.[0-9]+\\.[0-9]+\\] - ${date}$")
endif()
if(NOT headings)
    message(FATAL_ERROR "CHANGELOG.md has no matching '## ' heading")
endif()
list(GET headings 0 heading)
if(MPCABI_RELEASE_TAG)
    if(NOT MPCABI_RELEASE_TAG STREQUAL "v${MPCABI_VERSION}" OR NOT heading MATCHES "^## \\[${escaped}\\] ")
        message(FATAL_ERROR "tag ${MPCABI_RELEASE_TAG}, version ${MPCABI_VERSION} and the newest CHANGELOG.md "
                            "release '${heading}' disagree")
    endif()
elseif(NOT heading MATCHES "^## (\\[Unreleased\\]|Unreleased|\\[${escaped}\\] - ${date})$")
    message(FATAL_ERROR "CHANGELOG.md starts with '${heading}', not '## [Unreleased]' or "
                        "'## [${MPCABI_VERSION}] - YYYY-MM-DD'")
endif()
message(STATUS "mpcabi ${MPCABI_VERSION}: version, examples and CHANGELOG.md agree")
