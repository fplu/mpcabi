// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// setLastError(), and the detail spellings of <mpcabi/last_error.hpp> that library code and tests use.

#pragma once

#include <mpcabi/config.hpp>
#include <mpcabi/last_error.hpp>

namespace mpcabi::detail
{
    MPCABI_BEGIN_NAMESPACE

    using LastErrorCode = mpcabi::LastErrorCode;

    /// Records `code` and `message` (null for none; cut at 255 bytes) as the calling thread's last error.
    inline void setLastError(const LastErrorCode code, const char* const message) noexcept
    {
        LastErrorState& state = lastErrorState();
        state.code = code;
        state.message.clear();
        state.message.append(message);
    }

    inline void clearLastError() noexcept
    {
        mpcabi::clearLastError();
    }

    inline const char* lastErrorMessage() noexcept
    {
        return mpcabi::lastErrorMessage();
    }

    inline LastErrorCode lastErrorCode() noexcept
    {
        return mpcabi::lastErrorCode();
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::detail
