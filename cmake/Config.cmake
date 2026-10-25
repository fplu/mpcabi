# Compile-time limits of one mpcabi build.
#
# Every option is a cache variable validated here. The values are written to
# ${PROJECT_BINARY_DIR}/include/mpcabi/config_values.hpp, which <mpcabi/config.hpp> includes. Consumers never pass
# these values as compile definitions; a conflicting definition stops the build with #error.

# Declares one integer option and validates its value against an inclusive range.
function(mpcabi_integer_option name default minimum maximum description)
    set(${name} "${default}" CACHE STRING "${description} (${minimum}..${maximum})")
    set(value "${${name}}")
    if(NOT value MATCHES "^(0|[1-9][0-9]*)$")
        message(FATAL_ERROR "${name} must be a decimal integer in ${minimum}..${maximum}, got '${value}'")
    endif()
    string(LENGTH "${value}" length)
    if(length GREATER 10 OR value LESS minimum OR value GREATER maximum)
        message(FATAL_ERROR "${name} must be in ${minimum}..${maximum}, got ${value}")
    endif()
endfunction()

mpcabi_integer_option(MPCABI_MAX_FUNCTION_COUNT 256 1 65535 "Functions per FunctionCollection")
mpcabi_integer_option(MPCABI_MAX_CALLBACK_TYPE_COUNT 64 1 4096 "Callback types per registry")
mpcabi_integer_option(MPCABI_MAX_CALLBACK_SLOT_COUNT 64 1 4096 "Callback stub slots per callback type")
mpcabi_integer_option(MPCABI_MAX_CALLBACK_OBJECT_COUNT 256 1 65535 "Exported callback objects per connection")
mpcabi_integer_option(MPCABI_MAX_FRAME_DEPTH 64 2 1024 "Nested call depth")
mpcabi_integer_option(MPCABI_MAX_FUNCTION_NAME_BYTES 128 32 1024 "Function name bytes including the terminator")
mpcabi_integer_option(MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES 512 32 4096
                      "Callback type name bytes including the terminator")
mpcabi_integer_option(MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT 8 0 64 "Pointer copies attached to one callback call")
mpcabi_integer_option(MPCABI_MAX_OBJECT_NAME_BYTES 128 32 200 "Object name bytes including the terminator")
mpcabi_integer_option(MPCABI_MAX_HEAP_SEGMENT_COUNT 256 1 65535 "Segments per shared heap")
mpcabi_integer_option(MPCABI_MAX_FAULT_MAPPED_HEAPS 64 1 1024 "Fault-mapped heaps per process")
mpcabi_integer_option(MPCABI_MAX_STACK_BYTES 16777216 4096 1073741824 "Upper bound for a negotiated stack size")
mpcabi_integer_option(MPCABI_POSIX_PRIORITY_INHERITANCE 0 0 1 "Use PTHREAD_PRIO_INHERIT for mpcabi mutexes")

# Values that change a declaration, a struct layout or a wire layout. They select the inline namespace, so objects
# compiled against different values fail to link together.
set(MPCABI_LAYOUT_OPTIONS
    MPCABI_MAX_FUNCTION_COUNT
    MPCABI_MAX_CALLBACK_TYPE_COUNT
    MPCABI_MAX_CALLBACK_SLOT_COUNT
    MPCABI_MAX_CALLBACK_OBJECT_COUNT
    MPCABI_MAX_FRAME_DEPTH
    MPCABI_MAX_FUNCTION_NAME_BYTES
    MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES
    MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT
    MPCABI_MAX_OBJECT_NAME_BYTES
    MPCABI_MAX_HEAP_SEGMENT_COUNT
    MPCABI_MAX_FAULT_MAPPED_HEAPS
    MPCABI_MAX_STACK_BYTES)

set(MPCABI_LAYOUT_FINGERPRINT_INPUT "")
foreach(option IN LISTS MPCABI_LAYOUT_OPTIONS)
    string(APPEND MPCABI_LAYOUT_FINGERPRINT_INPUT "${option}=${${option}};")
endforeach()
string(SHA256 MPCABI_LAYOUT_FINGERPRINT_HASH "${MPCABI_LAYOUT_FINGERPRINT_INPUT}")
string(SUBSTRING "${MPCABI_LAYOUT_FINGERPRINT_HASH}" 0 12 MPCABI_LAYOUT_FINGERPRINT_SHORT)
set(MPCABI_CONFIG_NAMESPACE "cfg_${MPCABI_LAYOUT_FINGERPRINT_SHORT}")

set(MPCABI_GENERATED_INCLUDE_DIR "${PROJECT_BINARY_DIR}/include")
configure_file("${PROJECT_SOURCE_DIR}/cmake/config_values.hpp.in"
               "${MPCABI_GENERATED_INCLUDE_DIR}/mpcabi/config_values.hpp" @ONLY)
