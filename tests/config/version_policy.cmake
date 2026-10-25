# Includes the package version file VERSION_FILE the way find_package(mpcabi <request>) does, with requests around the
# package version VERSION: its major.minor and the version itself are compatible, the next minor is not, and the
# previous minor only from 1.0 on, since a 0.x minor release may break the API. Run with cmake -P.

function(expect request compatible)
    string(REPLACE "." ";" parts "${request}")
    list(GET parts 0 PACKAGE_FIND_VERSION_MAJOR)
    list(GET parts 1 PACKAGE_FIND_VERSION_MINOR)
    set(PACKAGE_FIND_VERSION "${request}")
    include("${VERSION_FILE}")
    if(NOT PACKAGE_VERSION_COMPATIBLE STREQUAL compatible)
        message(FATAL_ERROR "find_package(mpcabi ${request}) of mpcabi ${PACKAGE_VERSION}: compatible is "
                            "${PACKAGE_VERSION_COMPATIBLE}, expected ${compatible}")
    endif()
    message(STATUS "find_package(mpcabi ${request}) of mpcabi ${PACKAGE_VERSION}: compatible is ${compatible}")
endfunction()

string(REPLACE "." ";" parts "${VERSION}")
list(GET parts 0 major)
list(GET parts 1 minor)
math(EXPR next "${minor} + 1")
expect("${major}.${minor}" TRUE)
expect("${VERSION}" TRUE)
expect("${major}.${next}" FALSE)
if(minor GREATER 0)
    math(EXPR previous "${minor} - 1")
    if(major EQUAL 0)
        expect("${major}.${previous}" FALSE)
    else()
        expect("${major}.${previous}" TRUE)
    endif()
endif()
