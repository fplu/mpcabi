/* Copyright (c) fplu
 * SPDX-License-Identifier: MIT */

/* The C API headers compiled as C99 without extensions (MSVC compiles this file as C) and called from C, for the C++
 * contract test. Aggregates take constant initializers only: MSVC's C compiler warns about others at /W4 (C4204). */

#include <mpcabi/c_api.h>

/* C99 has no _Static_assert: a negative array size stops the build. */
typedef char mpcabi_check_status_size[(sizeof(mpcabi_status) == 4U) ? 1 : -1];
typedef char mpcabi_check_ok[(mpcabi_status_ok == 0) ? 1 : -1];
typedef char mpcabi_check_invalid_argument[(mpcabi_status_invalid_argument == 1) ? 1 : -1];
typedef char mpcabi_check_timeout[(mpcabi_status_timeout == 2) ? 1 : -1];
typedef char mpcabi_check_invalid_name[(mpcabi_status_invalid_name == 3) ? 1 : -1];
typedef char mpcabi_check_protocol_mismatch[(mpcabi_status_protocol_mismatch == 4) ? 1 : -1];
typedef char mpcabi_check_exhausted[(mpcabi_status_exhausted == 5) ? 1 : -1];
typedef char mpcabi_check_os_error[(mpcabi_status_os_error == 6) ? 1 : -1];
typedef char mpcabi_check_runtime_error[(mpcabi_status_runtime_error == 7) ? 1 : -1];
typedef char mpcabi_check_abandoned[(mpcabi_status_abandoned == 8) ? 1 : -1];
typedef char mpcabi_check_closed[(mpcabi_status_closed == 9) ? 1 : -1];
typedef char mpcabi_check_remote_error[(mpcabi_status_remote_error == 10) ? 1 : -1];
typedef char mpcabi_check_force_32bit[(mpcabi_status_force_32bit == 0x7FFFFFFF) ? 1 : -1];
typedef char mpcabi_check_options_size[((sizeof(void*) != 8U) || (sizeof(mpcabi_heap_options) == 40U)) ? 1 : -1];

int mpcabi_c99_check(void);

/* Returns the number of C API functions whose address it took through a pointer of the exact type, or -1 when a
 * call did not return what the headers promise. */
int mpcabi_c99_check(void)
{
    mpcabi_status(MPCABI_CALL * last_error_code)(void) = &mpcabi_last_error_code;
    const char*(MPCABI_CALL * last_error_message)(void) = &mpcabi_last_error_message;
    void(MPCABI_CALL * last_error_clear)(void) = &mpcabi_last_error_clear;
    const char*(MPCABI_CALL * status_string)(mpcabi_status) = &mpcabi_status_string;
    uint32_t(MPCABI_CALL * version)(void) = &mpcabi_version;
    const char*(MPCABI_CALL * version_string)(void) = &mpcabi_version_string;
    uint32_t(MPCABI_CALL * protocol_version)(void) = &mpcabi_protocol_version;
    size_t(MPCABI_CALL * max_object_name_length)(void) = &mpcabi_max_object_name_length;
    mpcabi_status(MPCABI_CALL * options_init)(mpcabi_heap_options*, size_t) = &mpcabi_heap_options_init;
    mpcabi_status(MPCABI_CALL * heap_create)(const char*, size_t, size_t, size_t, const mpcabi_heap_options*,
                                             mpcabi_heap_handle**) = &mpcabi_heap_create;
    mpcabi_status(MPCABI_CALL * heap_open)(const char*, const mpcabi_heap_options*, mpcabi_heap_handle**) =
        &mpcabi_heap_open;
    mpcabi_status(MPCABI_CALL * heap_close)(mpcabi_heap_handle*) = &mpcabi_heap_close;
    mpcabi_status(MPCABI_CALL * heap_alloc)(mpcabi_heap_handle*, size_t, void**) = &mpcabi_heap_alloc;
    mpcabi_status(MPCABI_CALL * heap_alloc_zeroed)(mpcabi_heap_handle*, size_t, size_t, void**) =
        &mpcabi_heap_alloc_zeroed;
    void*(MPCABI_CALL * heap_malloc)(mpcabi_heap_handle*, size_t) = &mpcabi_heap_malloc;
    void*(MPCABI_CALL * heap_calloc)(mpcabi_heap_handle*, size_t, size_t) = &mpcabi_heap_calloc;
    mpcabi_status(MPCABI_CALL * heap_free)(mpcabi_heap_handle*, void*) = &mpcabi_heap_free;
    mpcabi_status(MPCABI_CALL * heap_refresh)(mpcabi_heap_handle*) = &mpcabi_heap_refresh;
    mpcabi_status(MPCABI_CALL * contains)(const mpcabi_heap_handle*, const void*, int*) = &mpcabi_heap_contains;
    mpcabi_status(MPCABI_CALL * is_owner)(const mpcabi_heap_handle*, int*) = &mpcabi_heap_is_owner;
    mpcabi_status(MPCABI_CALL * base_address)(const mpcabi_heap_handle*, uintptr_t*) = &mpcabi_heap_base_address;
    mpcabi_status(MPCABI_CALL * reserved_bytes)(const mpcabi_heap_handle*, size_t*) = &mpcabi_heap_reserved_bytes;
    mpcabi_status(MPCABI_CALL * segment_bytes)(const mpcabi_heap_handle*, size_t*) = &mpcabi_heap_segment_bytes;
    mpcabi_status(MPCABI_CALL * segment_count)(const mpcabi_heap_handle*, size_t*) = &mpcabi_heap_segment_count;
    mpcabi_status(MPCABI_CALL * segment_capacity)(const mpcabi_heap_handle*, size_t*) = &mpcabi_heap_segment_capacity;
    mpcabi_status(MPCABI_CALL * max_allocation_bytes)(const mpcabi_heap_handle*, size_t*) =
        &mpcabi_heap_max_allocation_bytes;
    size_t(MPCABI_CALL * max_name_length)(void) = &mpcabi_heap_max_name_length;
    size_t(MPCABI_CALL * max_segment_count)(void) = &mpcabi_heap_max_segment_count;
    size_t(MPCABI_CALL * min_segment_bytes)(void) = &mpcabi_heap_min_segment_bytes;
    size_t(MPCABI_CALL * max_segment_bytes)(void) = &mpcabi_heap_max_segment_bytes;
    size_t(MPCABI_CALL * page_size)(void) = &mpcabi_heap_page_size;
    size_t(MPCABI_CALL * base_alignment)(void) = &mpcabi_heap_base_alignment;
    size_t(MPCABI_CALL * alignment)(void) = &mpcabi_heap_alignment;
    size_t(MPCABI_CALL * max_open_heaps)(void) = &mpcabi_heap_max_open_heaps;
    uint32_t(MPCABI_CALL * layout_version)(void) = &mpcabi_heap_layout_version;
    mpcabi_heap_options options;
    mpcabi_heap_handle* heap = NULL;
    int count = 0;

    count += (last_error_code != 0) + (last_error_message != 0) + (last_error_clear != 0) + (status_string != 0);
    count += (version != 0) + (version_string != 0) + (protocol_version != 0) + (max_object_name_length != 0);
    count += (options_init != 0) + (heap_create != 0) + (heap_open != 0) + (heap_close != 0) + (heap_alloc != 0);
    count +=
        (heap_alloc_zeroed != 0) + (heap_malloc != 0) + (heap_calloc != 0) + (heap_free != 0) + (heap_refresh != 0);
    count += (contains != 0) + (is_owner != 0) + (base_address != 0) + (reserved_bytes != 0) + (segment_bytes != 0);
    count += (segment_count != 0) + (segment_capacity != 0) + (max_allocation_bytes != 0) + (max_name_length != 0);
    count += (max_segment_count != 0) + (min_segment_bytes != 0) + (max_segment_bytes != 0) + (page_size != 0);
    count += (base_alignment != 0) + (alignment != 0) + (max_open_heaps != 0) + (layout_version != 0);

    if ((mpcabi_version() != MPCABI_VERSION_NUMBER) || (mpcabi_status_string(mpcabi_status_ok) == NULL))
    {
        return -1;
    }
    if (mpcabi_heap_options_init(&options, sizeof options) != mpcabi_status_ok)
    {
        return -1;
    }
    if ((mpcabi_heap_create(NULL, 0U, 0U, 0U, &options, &heap) != mpcabi_status_invalid_argument) || (heap != NULL))
    {
        return -1;
    }
    if ((mpcabi_heap_open("", NULL, &heap) != mpcabi_status_invalid_name) || (heap != NULL) ||
        (mpcabi_last_error_code() != mpcabi_status_invalid_name) || (mpcabi_last_error_message()[0] == '\0'))
    {
        return -1;
    }
    mpcabi_last_error_clear();
    return count;
}
