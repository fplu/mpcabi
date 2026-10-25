// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Compile-time limits of the mpcabi build, set by CMake cache variables.
///
/// Every `MPCABI_X` macro below is defined from `MPCABI_CONFIGURED_X` in the generated <mpcabi/config_values.hpp>.
/// The constants of <mpcabi/rpc/limits.hpp> and <mpcabi/heap/limits.hpp>, and SharedMutexWord for
/// MPCABI_POSIX_PRIORITY_INHERITANCE, say what each limit bounds; docs/reference/limits.md gives defaults and ranges.
/// Change a limit by reconfiguring mpcabi (for example `-DMPCABI_MAX_FUNCTION_COUNT=512`); defining `MPCABI_X` with
/// a different value in a consumer stops the build with `#error`. All C++ declarations of mpcabi live in the inline
/// namespace `MPCABI_CONFIG_NAMESPACE`, so objects built against different limits fail to link together; MSVC also
/// reports the mismatch through `#pragma detect_mismatch`. MPCABI_API comes from the generated <mpcabi/export.h>.

#pragma once

#include <mpcabi/config_values.hpp>
#include <mpcabi/export.h>

// clang-format off
#if defined(MPCABI_MAX_FUNCTION_COUNT)
#if (MPCABI_MAX_FUNCTION_COUNT) != (MPCABI_CONFIGURED_MAX_FUNCTION_COUNT)
#error "MPCABI_MAX_FUNCTION_COUNT differs from the value mpcabi was built with (MPCABI_CONFIGURED_MAX_FUNCTION_COUNT); reconfigure mpcabi instead of defining it"
#endif
#else
#define MPCABI_MAX_FUNCTION_COUNT MPCABI_CONFIGURED_MAX_FUNCTION_COUNT
#endif

#if defined(MPCABI_MAX_CALLBACK_TYPE_COUNT)
#if (MPCABI_MAX_CALLBACK_TYPE_COUNT) != (MPCABI_CONFIGURED_MAX_CALLBACK_TYPE_COUNT)
#error "MPCABI_MAX_CALLBACK_TYPE_COUNT differs from the value mpcabi was built with (MPCABI_CONFIGURED_MAX_CALLBACK_TYPE_COUNT); reconfigure mpcabi instead of defining it"
#endif
#else
#define MPCABI_MAX_CALLBACK_TYPE_COUNT MPCABI_CONFIGURED_MAX_CALLBACK_TYPE_COUNT
#endif

#if defined(MPCABI_MAX_CALLBACK_SLOT_COUNT)
#if (MPCABI_MAX_CALLBACK_SLOT_COUNT) != (MPCABI_CONFIGURED_MAX_CALLBACK_SLOT_COUNT)
#error "MPCABI_MAX_CALLBACK_SLOT_COUNT differs from the value mpcabi was built with (MPCABI_CONFIGURED_MAX_CALLBACK_SLOT_COUNT); reconfigure mpcabi instead of defining it"
#endif
#else
#define MPCABI_MAX_CALLBACK_SLOT_COUNT MPCABI_CONFIGURED_MAX_CALLBACK_SLOT_COUNT
#endif

#if defined(MPCABI_MAX_CALLBACK_OBJECT_COUNT)
#if (MPCABI_MAX_CALLBACK_OBJECT_COUNT) != (MPCABI_CONFIGURED_MAX_CALLBACK_OBJECT_COUNT)
#error "MPCABI_MAX_CALLBACK_OBJECT_COUNT differs from the value mpcabi was built with (MPCABI_CONFIGURED_MAX_CALLBACK_OBJECT_COUNT); reconfigure mpcabi instead of defining it"
#endif
#else
#define MPCABI_MAX_CALLBACK_OBJECT_COUNT MPCABI_CONFIGURED_MAX_CALLBACK_OBJECT_COUNT
#endif

#if defined(MPCABI_MAX_FRAME_DEPTH)
#if (MPCABI_MAX_FRAME_DEPTH) != (MPCABI_CONFIGURED_MAX_FRAME_DEPTH)
#error "MPCABI_MAX_FRAME_DEPTH differs from the value mpcabi was built with (MPCABI_CONFIGURED_MAX_FRAME_DEPTH); reconfigure mpcabi instead of defining it"
#endif
#else
#define MPCABI_MAX_FRAME_DEPTH MPCABI_CONFIGURED_MAX_FRAME_DEPTH
#endif

#if defined(MPCABI_MAX_FUNCTION_NAME_BYTES)
#if (MPCABI_MAX_FUNCTION_NAME_BYTES) != (MPCABI_CONFIGURED_MAX_FUNCTION_NAME_BYTES)
#error "MPCABI_MAX_FUNCTION_NAME_BYTES differs from the value mpcabi was built with (MPCABI_CONFIGURED_MAX_FUNCTION_NAME_BYTES); reconfigure mpcabi instead of defining it"
#endif
#else
#define MPCABI_MAX_FUNCTION_NAME_BYTES MPCABI_CONFIGURED_MAX_FUNCTION_NAME_BYTES
#endif

#if defined(MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES)
#if (MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES) != (MPCABI_CONFIGURED_MAX_CALLBACK_TYPE_NAME_BYTES)
#error "MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES differs from the value mpcabi was built with (MPCABI_CONFIGURED_MAX_CALLBACK_TYPE_NAME_BYTES); reconfigure mpcabi instead of defining it"
#endif
#else
#define MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES MPCABI_CONFIGURED_MAX_CALLBACK_TYPE_NAME_BYTES
#endif

#if defined(MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT)
#if (MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT) != (MPCABI_CONFIGURED_MAX_CALLBACK_POINTER_COPY_COUNT)
#error "MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT differs from the value mpcabi was built with (MPCABI_CONFIGURED_MAX_CALLBACK_POINTER_COPY_COUNT); reconfigure mpcabi instead of defining it"
#endif
#else
#define MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT MPCABI_CONFIGURED_MAX_CALLBACK_POINTER_COPY_COUNT
#endif

#if defined(MPCABI_MAX_OBJECT_NAME_BYTES)
#if (MPCABI_MAX_OBJECT_NAME_BYTES) != (MPCABI_CONFIGURED_MAX_OBJECT_NAME_BYTES)
#error "MPCABI_MAX_OBJECT_NAME_BYTES differs from the value mpcabi was built with (MPCABI_CONFIGURED_MAX_OBJECT_NAME_BYTES); reconfigure mpcabi instead of defining it"
#endif
#else
#define MPCABI_MAX_OBJECT_NAME_BYTES MPCABI_CONFIGURED_MAX_OBJECT_NAME_BYTES
#endif

#if defined(MPCABI_MAX_HEAP_SEGMENT_COUNT)
#if (MPCABI_MAX_HEAP_SEGMENT_COUNT) != (MPCABI_CONFIGURED_MAX_HEAP_SEGMENT_COUNT)
#error "MPCABI_MAX_HEAP_SEGMENT_COUNT differs from the value mpcabi was built with (MPCABI_CONFIGURED_MAX_HEAP_SEGMENT_COUNT); reconfigure mpcabi instead of defining it"
#endif
#else
#define MPCABI_MAX_HEAP_SEGMENT_COUNT MPCABI_CONFIGURED_MAX_HEAP_SEGMENT_COUNT
#endif

#if defined(MPCABI_MAX_FAULT_MAPPED_HEAPS)
#if (MPCABI_MAX_FAULT_MAPPED_HEAPS) != (MPCABI_CONFIGURED_MAX_FAULT_MAPPED_HEAPS)
#error "MPCABI_MAX_FAULT_MAPPED_HEAPS differs from the value mpcabi was built with (MPCABI_CONFIGURED_MAX_FAULT_MAPPED_HEAPS); reconfigure mpcabi instead of defining it"
#endif
#else
#define MPCABI_MAX_FAULT_MAPPED_HEAPS MPCABI_CONFIGURED_MAX_FAULT_MAPPED_HEAPS
#endif

#if defined(MPCABI_MAX_STACK_BYTES)
#if (MPCABI_MAX_STACK_BYTES) != (MPCABI_CONFIGURED_MAX_STACK_BYTES)
#error "MPCABI_MAX_STACK_BYTES differs from the value mpcabi was built with (MPCABI_CONFIGURED_MAX_STACK_BYTES); reconfigure mpcabi instead of defining it"
#endif
#else
#define MPCABI_MAX_STACK_BYTES MPCABI_CONFIGURED_MAX_STACK_BYTES
#endif

#if defined(MPCABI_POSIX_PRIORITY_INHERITANCE)
#if (MPCABI_POSIX_PRIORITY_INHERITANCE) != (MPCABI_CONFIGURED_POSIX_PRIORITY_INHERITANCE)
#error "MPCABI_POSIX_PRIORITY_INHERITANCE differs from the value mpcabi was built with (MPCABI_CONFIGURED_POSIX_PRIORITY_INHERITANCE); reconfigure mpcabi instead of defining it"
#endif
#else
#define MPCABI_POSIX_PRIORITY_INHERITANCE MPCABI_CONFIGURED_POSIX_PRIORITY_INHERITANCE
#endif

// clang-format on

static_assert((MPCABI_MAX_FUNCTION_COUNT >= 1) && (MPCABI_MAX_FUNCTION_COUNT <= 65535),
              "MPCABI_MAX_FUNCTION_COUNT must be in 1..65535");
static_assert((MPCABI_MAX_CALLBACK_TYPE_COUNT >= 1) && (MPCABI_MAX_CALLBACK_TYPE_COUNT <= 4096),
              "MPCABI_MAX_CALLBACK_TYPE_COUNT must be in 1..4096");
static_assert((MPCABI_MAX_CALLBACK_SLOT_COUNT >= 1) && (MPCABI_MAX_CALLBACK_SLOT_COUNT <= 4096),
              "MPCABI_MAX_CALLBACK_SLOT_COUNT must be in 1..4096");
static_assert((MPCABI_MAX_CALLBACK_OBJECT_COUNT >= 1) && (MPCABI_MAX_CALLBACK_OBJECT_COUNT <= 65535),
              "MPCABI_MAX_CALLBACK_OBJECT_COUNT must be in 1..65535");
static_assert((MPCABI_MAX_FRAME_DEPTH >= 2) && (MPCABI_MAX_FRAME_DEPTH <= 1024),
              "MPCABI_MAX_FRAME_DEPTH must be in 2..1024");
static_assert((MPCABI_MAX_FUNCTION_NAME_BYTES >= 32) && (MPCABI_MAX_FUNCTION_NAME_BYTES <= 1024),
              "MPCABI_MAX_FUNCTION_NAME_BYTES must be in 32..1024");
static_assert((MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES >= 32) && (MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES <= 4096),
              "MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES must be in 32..4096");
static_assert((MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT >= 0) && (MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT <= 64),
              "MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT must be in 0..64");
static_assert((MPCABI_MAX_OBJECT_NAME_BYTES >= 32) && (MPCABI_MAX_OBJECT_NAME_BYTES <= 200),
              "MPCABI_MAX_OBJECT_NAME_BYTES must be in 32..200");
static_assert((MPCABI_MAX_HEAP_SEGMENT_COUNT >= 1) && (MPCABI_MAX_HEAP_SEGMENT_COUNT <= 65535),
              "MPCABI_MAX_HEAP_SEGMENT_COUNT must be in 1..65535");
static_assert((MPCABI_MAX_FAULT_MAPPED_HEAPS >= 1) && (MPCABI_MAX_FAULT_MAPPED_HEAPS <= 1024),
              "MPCABI_MAX_FAULT_MAPPED_HEAPS must be in 1..1024");
static_assert((MPCABI_MAX_STACK_BYTES >= 4096) && (MPCABI_MAX_STACK_BYTES <= 1073741824),
              "MPCABI_MAX_STACK_BYTES must be in 4096..1073741824");
static_assert((MPCABI_POSIX_PRIORITY_INHERITANCE == 0) || (MPCABI_POSIX_PRIORITY_INHERITANCE == 1),
              "MPCABI_POSIX_PRIORITY_INHERITANCE must be 0 or 1");

#if defined(_MSC_VER)
#pragma detect_mismatch("mpcabi_config", MPCABI_CONFIG_NAMESPACE_STRING)
#endif

/// Opens the configuration-specific inline namespace inside an mpcabi namespace. Pair with MPCABI_END_NAMESPACE.
#define MPCABI_BEGIN_NAMESPACE                                                                                         \
    inline namespace MPCABI_CONFIG_NAMESPACE                                                                           \
    {
/// Closes the namespace opened by MPCABI_BEGIN_NAMESPACE.
#define MPCABI_END_NAMESPACE }
