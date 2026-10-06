// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the C ABI surface for c_api.h.

#pragma once

#include <mpcabi/c_api/error.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#define MPCABI_C_API_NOEXCEPT noexcept
extern "C"
{
#else
#define MPCABI_C_API_NOEXCEPT
#endif

    /** Opaque shared heap handle. */
    typedef struct mpcabi_heap_handle mpcabi_heap_handle;

    /** Shared heap operation status. */
    typedef enum mpcabi_heap_status
    {
        /** Operation completed successfully. */
        mpcabi_heap_status_ok = 0,

        /** A caller supplied an invalid argument. */
        mpcabi_heap_status_invalid_argument = 1,

        /** Heap memory was exhausted. */
        mpcabi_heap_status_exhausted = 2,

        /** An operating-system operation failed. */
        mpcabi_heap_status_os_error = 3,

        /** An unspecified heap error occurred. */
        mpcabi_heap_status_error = 4
    } mpcabi_heap_status;


    /** Creates a new server-owned fixed-address heap. Fails if the heap already exists. */
    mpcabi_heap_status mpcabi_heap_create(const char* name, size_t reserved_bytes, size_t segment_bytes,
                                          size_t max_segments, mpcabi_heap_handle** out_handle) MPCABI_C_API_NOEXCEPT;

    /** Creates a new server-owned heap at an explicit fixed base address. Fails if the heap already exists. */
    mpcabi_heap_status mpcabi_heap_create_at(const char* name, size_t reserved_bytes, size_t segment_bytes,
                                             size_t max_segments, uintptr_t fixed_base_address,
                                             mpcabi_heap_handle** out_handle) MPCABI_C_API_NOEXCEPT;

    /** Opens an existing server-owned heap at the exact fixed address selected by that server. */
    mpcabi_heap_status mpcabi_heap_open_existing_server_heap(const char* name,
                                                             mpcabi_heap_handle** out_handle) MPCABI_C_API_NOEXCEPT;

    /** Opens an existing server-owned heap at an explicit fixed base address. */
    mpcabi_heap_status mpcabi_heap_open_existing_server_heap_at(const char* name, uintptr_t fixed_base_address,
                                                                mpcabi_heap_handle** out_handle) MPCABI_C_API_NOEXCEPT;

    /** Destroys a process-local heap handle without destroying the shared heap itself. */
    void mpcabi_heap_destroy(mpcabi_heap_handle* handle) MPCABI_C_API_NOEXCEPT;

    /** Allocates memory from a heap handle. */
    void* mpcabi_heap_malloc(mpcabi_heap_handle* handle, size_t bytes) MPCABI_C_API_NOEXCEPT;

    /** Allocates zero-initialized memory from a heap handle. */
    void* mpcabi_heap_calloc(mpcabi_heap_handle* handle, size_t count, size_t bytes) MPCABI_C_API_NOEXCEPT;

    /** Releases memory through a heap handle. */
    void mpcabi_heap_free(mpcabi_heap_handle* handle, void* pointer) MPCABI_C_API_NOEXCEPT;


    /** Returns non-zero when raw heap pointers may be shared with peers mapped at the same addresses. */
    int mpcabi_heap_supports_raw_pointers(mpcabi_heap_handle* handle) MPCABI_C_API_NOEXCEPT;

    /** Returns the fixed base address used by raw-pointer mode, or zero for an invalid handle. */
    uintptr_t mpcabi_heap_fixed_base_address(mpcabi_heap_handle* handle) MPCABI_C_API_NOEXCEPT;

    /** Returns the reserved byte size of the fixed-address heap window. */
    size_t mpcabi_heap_reserved_bytes(mpcabi_heap_handle* handle) MPCABI_C_API_NOEXCEPT;

    /** Returns non-zero when pointer belongs to a mapped segment of this heap. */
    int mpcabi_heap_contains(mpcabi_heap_handle* handle, const void* pointer) MPCABI_C_API_NOEXCEPT;

#ifdef __cplusplus
}
#endif
#undef MPCABI_C_API_NOEXCEPT
