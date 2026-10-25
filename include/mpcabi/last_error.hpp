// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Failure codes and the per-thread last error.

#pragma once

#include <mpcabi/config.hpp>
#include <mpcabi/detail/static_string.hpp>

namespace mpcabi
{
    MPCABI_BEGIN_NAMESPACE

    /// Code of a failure, as RpcError::code(), HeapError::code() and lastErrorCode() report it. Each value equals the
    /// C mpcabi_status of the same name: mpcabi_status_ok for None, mpcabi_status_remote_error for Remote. Values never
    /// change or get reused; later versions may add some, so treat an unknown value as a failure. Branch on the code,
    /// not on the message, whose text may change in any release.
    enum class LastErrorCode
    {
        /// No failure was recorded on this thread since it started or since clearLastError().
        None = 0,

        /// An argument, option or handle is out of range, or a pointer lies outside the heap: fix the call.
        InvalidArgument = 1,

        /// A bounded wait ended first, or another process is still setting the object up: retry later.
        Timeout = 2,

        /// A name is empty, too long or has characters outside `[A-Za-z0-9._-]`: fix the name.
        InvalidName = 3,

        /// The other side was built with another protocol, layout version, data model or limit, which the message
        /// names, or mpcabi metadata in shared memory failed validation: build both sides from the same mpcabi and
        /// limits, or recreate the heap.
        ProtocolMismatch = 4,

        /// A bounded resource ran out (memory, heap or stack space, a table or its slots, a thread): free some or retry
        /// later, or raise the limit the message names.
        Exhausted = 5,

        /// An operating-system call failed; the message names the object, the call and the error number.
        OsError = 6,

        /// A failure no other code describes; the message says what failed.
        RuntimeError = 7,

        /// A process died while it held shared state that could not be recovered, or the heap was retired: recreate
        /// the object.
        Abandoned = 8,

        /// The peer died or closed the connection, or this side closed it: connect again.
        Closed = 9,

        /// A remote function or a callback handler threw; the message carries its text.
        Remote = 10
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi

namespace mpcabi::detail
{
    MPCABI_BEGIN_NAMESPACE

    struct LastErrorState final
    {
        LastErrorCode code;
        StaticString<256U> message;
    };

    /// The calling thread's last error. It is compiled into mpcabi, so a process has one instance per thread
    /// whatever module includes this header.
    MPCABI_API LastErrorState& lastErrorState() noexcept;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::detail

namespace mpcabi
{
    MPCABI_BEGIN_NAMESPACE

    /// Code of the last failure recorded on this thread, or None. A success leaves it as it was.
    inline LastErrorCode lastErrorCode() noexcept
    {
        return detail::lastErrorState().code;
    }

    /// Message of the last failure recorded on this thread, "" with None; valid until the next failure is recorded
    /// or clearLastError() runs on this thread.
    inline const char* lastErrorMessage() noexcept
    {
        return detail::lastErrorState().message.c_str();
    }

    /// Resets the last error of this thread to None and "".
    inline void clearLastError() noexcept
    {
        detail::LastErrorState& state = detail::lastErrorState();
        state.code = LastErrorCode::None;
        state.message.clear();
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi
