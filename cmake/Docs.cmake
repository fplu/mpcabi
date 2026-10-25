# Doxygen API reference of the public headers: mpcabi_docs fails on any Doxygen warning; mpcabi_docs_triage logs the
# declarations that have no comment.

option(MPCABI_BUILD_DOCS "Build the API reference with Doxygen" OFF)
if(NOT MPCABI_BUILD_DOCS)
    return()
endif()

find_package(Doxygen 1.9.8)
if(NOT DOXYGEN_FOUND)
    message(FATAL_ERROR "MPCABI_BUILD_DOCS needs Doxygen 1.9.8 or later: install it (apt-get install doxygen, or "
                        "https://www.doxygen.nl/download.html) or set DOXYGEN_EXECUTABLE")
endif()

set(MPCABI_DOCS_INPUT "${PROJECT_SOURCE_DIR}/include" "${PROJECT_SOURCE_DIR}/docs/doxygen/mainpage.md")
set(DOXYGEN_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/docs/api")
set(DOXYGEN_FILE_PATTERNS *.h *.hpp)
set(DOXYGEN_EXCLUDE_PATTERNS */detail/*)
set(DOXYGEN_EXCLUDE_SYMBOLS detail)
set(DOXYGEN_STRIP_FROM_PATH "${PROJECT_SOURCE_DIR}/include")
set(DOXYGEN_STRIP_FROM_INC_PATH "${PROJECT_SOURCE_DIR}/include")
set(DOXYGEN_USE_MDFILE_AS_MAINPAGE "${PROJECT_SOURCE_DIR}/docs/doxygen/mainpage.md")
set(DOXYGEN_EXAMPLE_PATH "${PROJECT_SOURCE_DIR}/examples" "${PROJECT_SOURCE_DIR}/tests/docs"
                         "${PROJECT_SOURCE_DIR}/tests/test_rpc_snippets.cpp")
set(DOXYGEN_EXTRACT_ALL YES)
set(DOXYGEN_JAVADOC_AUTOBRIEF YES)
set(DOXYGEN_DISTRIBUTE_GROUP_DOC YES)
set(DOXYGEN_MACRO_EXPANSION YES)
set(DOXYGEN_EXPAND_ONLY_PREDEF YES)
# Namespace, export, calling-convention and noexcept macros expand to nothing; __cplusplus reveals the C++ part of
# version.hpp.
set(DOXYGEN_PREDEFINED MPCABI_BEGIN_NAMESPACE= MPCABI_END_NAMESPACE= MPCABI_API= MPCABI_CALL= MPCABI_NOEXCEPT=
                       __cplusplus=201703L)
set(DOXYGEN_WARN_IF_UNDOCUMENTED NO)
set(DOXYGEN_WARN_IF_DOC_ERROR YES)
set(DOXYGEN_WARN_IF_INCOMPLETE_DOC YES)
set(DOXYGEN_WARN_NO_PARAMDOC NO)
set(DOXYGEN_WARN_AS_ERROR FAIL_ON_WARNINGS)
set(DOXYGEN_GENERATE_LATEX NO)
set(DOXYGEN_HAVE_DOT NO)
doxygen_add_docs(mpcabi_docs ${MPCABI_DOCS_INPUT} ALL COMMENT "Building the API reference")

# EXTRACT_ALL turns WARN_IF_UNDOCUMENTED off, so the triage target extracts only what has a comment.
set(DOXYGEN_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/docs/triage")
set(DOXYGEN_EXTRACT_ALL NO)
set(DOXYGEN_WARN_IF_UNDOCUMENTED YES)
set(DOXYGEN_WARN_AS_ERROR NO)
set(DOXYGEN_WARN_LOGFILE "${PROJECT_BINARY_DIR}/docs/triage-warnings.log")
doxygen_add_docs(mpcabi_docs_triage ${MPCABI_DOCS_INPUT} COMMENT "Listing undocumented declarations")

if(MPCABI_INSTALL)
    install(DIRECTORY "${PROJECT_BINARY_DIR}/docs/api/html" DESTINATION "${CMAKE_INSTALL_DOCDIR}/api")
endif()
