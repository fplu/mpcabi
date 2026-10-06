// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements error.cpp.

#include <mpcabi/c_api/error.h>
#include <mpcabi/detail/last_error.hpp>

namespace
{
    /// Converts the internal last-error code to the public C ABI value.
    mpcabi_error_code toCCode(const mpcabi::detail::LastErrorCode code) noexcept
    {
        switch (code)
        {
        case mpcabi::detail::LastErrorCode::None:
            return mpcabi_error_none;
        case mpcabi::detail::LastErrorCode::InvalidArgument:
            return mpcabi_error_invalid_argument;
        case mpcabi::detail::LastErrorCode::Timeout:
            return mpcabi_error_timeout;
        case mpcabi::detail::LastErrorCode::InvalidName:
            return mpcabi_error_invalid_name;
        case mpcabi::detail::LastErrorCode::ProtocolMismatch:
            return mpcabi_error_protocol_mismatch;
        case mpcabi::detail::LastErrorCode::Exhausted:
            return mpcabi_error_exhausted;
        case mpcabi::detail::LastErrorCode::OsError:
            return mpcabi_error_os_error;
        case mpcabi::detail::LastErrorCode::RuntimeError:
            return mpcabi_error_runtime_error;
        }
        return mpcabi_error_runtime_error;
    }
} // namespace

/// \brief Implements mpcabi_last_error_code.
extern "C" mpcabi_error_code mpcabi_last_error_code(void) noexcept
{
    return toCCode(mpcabi::detail::lastErrorCode());
}

/// \brief Implements mpcabi_last_error_message.
extern "C" const char* mpcabi_last_error_message(void) noexcept
{
    return mpcabi::detail::lastErrorMessage();
}

/// \brief Implements mpcabi_clear_last_error.
extern "C" void mpcabi_clear_last_error(void) noexcept
{
    mpcabi::detail::clearLastError();
}
