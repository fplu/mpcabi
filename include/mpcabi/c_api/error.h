// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the C ABI surface for error.h.

#pragma once

#ifdef __cplusplus
#define MPCABI_C_API_NOEXCEPT noexcept
extern "C"
{
#else
#define MPCABI_C_API_NOEXCEPT
#endif

    /** Stable thread-local error code used by the C ABI. */
    typedef enum mpcabi_error_code
    {
        /** No error is currently recorded for this thread. */
        mpcabi_error_none = 0,

        /** A caller supplied an invalid argument. */
        mpcabi_error_invalid_argument = 1,

        /** An initialization or connection handshake wait timed out. */
        mpcabi_error_timeout = 2,

        /** A shared-memory or OS object name is invalid. */
        mpcabi_error_invalid_name = 3,

        /** A protocol, ABI, or layout version mismatch was detected. */
        mpcabi_error_protocol_mismatch = 4,

        /** An allocation or bounded resource was exhausted. */
        mpcabi_error_exhausted = 5,

        /** An operating-system operation failed. */
        mpcabi_error_os_error = 6,

        /** An unspecified runtime error occurred. */
        mpcabi_error_runtime_error = 7
    } mpcabi_error_code;

    /** Returns the last error code recorded by this thread. */
    mpcabi_error_code mpcabi_last_error_code(void) MPCABI_C_API_NOEXCEPT;

    /** Returns the last error message recorded by this thread. The pointer stays valid until the next mpcabi call on
     * this thread. */
    const char* mpcabi_last_error_message(void) MPCABI_C_API_NOEXCEPT;

    /** Clears the last error recorded by this thread. */
    void mpcabi_clear_last_error(void) MPCABI_C_API_NOEXCEPT;

#ifdef __cplusplus
}
#endif
#undef MPCABI_C_API_NOEXCEPT
