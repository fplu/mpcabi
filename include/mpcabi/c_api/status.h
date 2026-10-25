/* Copyright (c) fplu
 * SPDX-License-Identifier: MIT */

/** \file
 *  Status codes and the per-thread last error of the mpcabi C API. */

#pragma once

#include <mpcabi/c_api/export.h>

#ifdef __cplusplus
extern "C"
{
#endif

    /** Result of every mpcabi C function that can fail, except mpcabi_heap_malloc() and mpcabi_heap_calloc(), which
     *  return NULL and record it as the last error. On failure every `out_` parameter holds NULL or 0. Each value
     *  equals the C++ mpcabi::LastErrorCode of the matching name: None for mpcabi_status_ok, Remote for
     *  mpcabi_status_remote_error. Existing values never change or get reused; later versions may add values, so
     *  treat an unknown one as a failure. Branch on the status, not on the message, whose text may change in any
     *  release.
     *  \snippet c_api.c heap */
    typedef enum mpcabi_status
    {
        /** The call succeeded. */
        mpcabi_status_ok = 0,

        /** A NULL handle or pointer, a size or option out of range, or a pointer outside the heap: fix the call. */
        mpcabi_status_invalid_argument = 1,

        /** A bounded wait ended first, or another process is still setting the object up: retry later. */
        mpcabi_status_timeout = 2,

        /** A name is empty, longer than mpcabi_max_object_name_length(), or has characters outside
         *  `[A-Za-z0-9._-]`: fix the name. */
        mpcabi_status_invalid_name = 3,

        /** The other side was built with another protocol, layout version, data model or limit, which the message
         *  names, or mpcabi metadata in shared memory failed validation: build both sides from the same mpcabi and
         *  limits, or recreate the heap. */
        mpcabi_status_protocol_mismatch = 4,

        /** A bounded resource ran out (heap space, segments, open heaps per process, memory): free some, or raise
         *  the limit the message names. */
        mpcabi_status_exhausted = 5,

        /** An operating-system call failed; the message names the object, the call and the error number. */
        mpcabi_status_os_error = 6,

        /** A failure no other status describes. */
        mpcabi_status_runtime_error = 7,

        /** A process died while it held shared state that could not be recovered, or the heap was retired:
         *  recreate the object. */
        mpcabi_status_abandoned = 8,

        /** The peer died or closed the connection, or this side closed it. */
        mpcabi_status_closed = 9,

        /** A remote function or a callback handler threw. */
        mpcabi_status_remote_error = 10,

        /** Not a status: keeps the type 32 bits wide on every ABI. */
        mpcabi_status_force_32bit = 0x7FFFFFFF
    } mpcabi_status;

    /** \name Last error
     *  Per thread: a failing mpcabi call records its status and message, and a successful call leaves them as they
     *  were.
     *  @{ */

    /** Status of the last failure on this thread; mpcabi_status_ok when none happened since the thread started or
     *  since mpcabi_last_error_clear(). */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_last_error_code(void) MPCABI_NOEXCEPT;

    /** Message of the last failure on this thread, "" when there is none; valid until the next failure or
     *  mpcabi_last_error_clear() on this thread. */
    MPCABI_API const char* MPCABI_CALL mpcabi_last_error_message(void) MPCABI_NOEXCEPT;

    /** Resets the last error of this thread to mpcabi_status_ok and "". */
    MPCABI_API void MPCABI_CALL mpcabi_last_error_clear(void) MPCABI_NOEXCEPT;

    /** @} */

    /** Name of `status`, such as "mpcabi_status_timeout", or "mpcabi_status_unknown" for a value this library does
     *  not know; static storage. */
    MPCABI_API const char* MPCABI_CALL mpcabi_status_string(mpcabi_status status) MPCABI_NOEXCEPT;

#ifdef __cplusplus
}
#endif
