// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Internal implementation helper. Not part of the public API.

#pragma once

#include <mpcabi/detail/static_string.hpp>

namespace mpcabi::detail
{

    /// Stable thread-local error code used by C ABI callers and runtime diagnostics.
    enum class LastErrorCode
    {
        /// No error is currently recorded for this thread.
        None = 0,

        /// A caller supplied an invalid argument.
        InvalidArgument = 1,

        /// An initialization or connection handshake wait timed out.
        Timeout = 2,

        /// A shared-memory or OS object name is invalid.
        InvalidName = 3,

        /// A protocol, ABI, or layout version mismatch was detected.
        ProtocolMismatch = 4,

        /// An allocation or bounded resource was exhausted.
        Exhausted = 5,

        /// An operating-system call failed.
        OsError = 6,

        /// An unspecified runtime error occurred.
        RuntimeError = 7
    };

    /// Stores one thread-local C ABI last-error value without dynamic allocation.
    struct LastErrorState final
    {
        /// Error code.
        LastErrorCode code;

        /// Fixed diagnostic string.
        StaticString<256U> message;
    };

    /// Returns the current thread's last-error storage.
    inline LastErrorState& lastErrorState() noexcept
    {
        static thread_local LastErrorState state{LastErrorCode::None, StaticString<256U>{}};
        return state;
    }

    /// Clears the current thread's last-error state.
    inline void clearLastError() noexcept
    {
        LastErrorState& state = lastErrorState();
        state.code = LastErrorCode::None;
        state.message.clear();
    }

    /// Sets the current thread's last-error state.
    inline void setLastError(const LastErrorCode code, const char* const message) noexcept
    {
        LastErrorState& state = lastErrorState();
        state.code = code;
        state.message.clear();
        state.message.append(message);
    }

    /// Returns the current thread's last-error message.
    inline const char* lastErrorMessage() noexcept
    {
        return lastErrorState().message.c_str();
    }

    /// Returns the current thread's last-error code.
    inline LastErrorCode lastErrorCode() noexcept
    {
        return lastErrorState().code;
    }

} // namespace mpcabi::detail
