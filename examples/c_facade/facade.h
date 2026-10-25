/* Copyright (c) fplu
 * SPDX-License-Identifier: MIT */

/** \file
 *  A C API over mpcabi::rpc::Client in a shared library, which C programs link or load at run time and Python calls
 *  through ctypes. Each function that can fail returns 0 on success, otherwise the mpcabi_status value of the failure
 *  (<mpcabi/c_api/status.h>), and facade_error() gives its text. No function throws. */

#pragma once

#include <stdint.h>

//! [export-macro]
#if defined(_WIN32)
#if defined(MPCABI_FACADE_BUILDING)
#define MPCABI_FACADE_API __declspec(dllexport)
#else
#define MPCABI_FACADE_API __declspec(dllimport)
#endif
#else
#define MPCABI_FACADE_API __attribute__((visibility("default")))
#endif
//! [export-macro]

#ifdef __cplusplus
#define MPCABI_FACADE_NOEXCEPT noexcept
#else
#define MPCABI_FACADE_NOEXCEPT
#endif

#ifdef __cplusplus
extern "C"
{
#endif

    /** A connection to the server of the example (server.cpp). A handle serves one thread at a time. */
    typedef struct facade_handle facade_handle;

    /** Receives a value of facade_count(), with the `context` passed there. */
    typedef void (*facade_on_value)(void* context, int32_t value);

    /** Connects to the server of `endpoint`; waits up to 10 s for it to start.
     *  \param endpoint the server's endpoint; copied
     *  \param out_handle receives a handle, also when the connection fails, so that facade_error() can say why: pass
     *         it to facade_close() in both cases. NULL when memory runs out.
     *  \return 0, or the failure: 1 (`out_handle` is NULL), 5 (memory ran out), or the code of the RpcError that
     *  rpc::connect() threw, such as 2 when no server answered */
    MPCABI_FACADE_API int facade_open(const char* endpoint, facade_handle** out_handle) MPCABI_FACADE_NOEXCEPT;

    /** Adds `left` and `right` on the server.
     *  \param out_sum receives the sum; 0 on failure
     *  \return 0, or the failure: 1 (a NULL argument), or the code of the RpcError of the call, such as 9 when the
     *  connection is closed or never opened */
    MPCABI_FACADE_API int facade_add(facade_handle* handle, int32_t left, int32_t right,
                                     int64_t* out_sum) MPCABI_FACADE_NOEXCEPT;

    /** Has the server count from 1 to `count`: it calls `on_value(context, value)` for each value, on this thread,
     *  before facade_count() returns, and never afterwards.
     *  \return 0, or the failure: 1 (a NULL argument), or the code of the RpcError of the call, such as 9 when the
     *  connection is closed or never opened */
    MPCABI_FACADE_API int facade_count(facade_handle* handle, int32_t count, facade_on_value on_value,
                                       void* context) MPCABI_FACADE_NOEXCEPT;

    /** Text of the last failure on `handle`, "" when its last call succeeded; valid until the next call on it. A
     *  NULL handle gives a text that says so. */
    MPCABI_FACADE_API const char* facade_error(const facade_handle* handle) MPCABI_FACADE_NOEXCEPT;

    /** Closes the connection and frees `handle`; NULL does nothing. */
    MPCABI_FACADE_API void facade_close(facade_handle* handle) MPCABI_FACADE_NOEXCEPT;

#ifdef __cplusplus
}
#endif
