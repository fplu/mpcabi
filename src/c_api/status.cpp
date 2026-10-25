// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <mpcabi/c_api/status.h>
#include <mpcabi/detail/last_error.hpp>

namespace
{
    using mpcabi::detail::LastErrorCode;

    constexpr bool sameValue(const LastErrorCode code, const mpcabi_status status) noexcept
    {
        return static_cast<int>(code) == static_cast<int>(status);
    }

    // The C API converts a LastErrorCode to its status with a cast.
    static_assert(sameValue(LastErrorCode::None, mpcabi_status_ok), "None");
    static_assert(sameValue(LastErrorCode::InvalidArgument, mpcabi_status_invalid_argument), "InvalidArgument");
    static_assert(sameValue(LastErrorCode::Timeout, mpcabi_status_timeout), "Timeout");
    static_assert(sameValue(LastErrorCode::InvalidName, mpcabi_status_invalid_name), "InvalidName");
    static_assert(sameValue(LastErrorCode::ProtocolMismatch, mpcabi_status_protocol_mismatch), "ProtocolMismatch");
    static_assert(sameValue(LastErrorCode::Exhausted, mpcabi_status_exhausted), "Exhausted");
    static_assert(sameValue(LastErrorCode::OsError, mpcabi_status_os_error), "OsError");
    static_assert(sameValue(LastErrorCode::RuntimeError, mpcabi_status_runtime_error), "RuntimeError");
    static_assert(sameValue(LastErrorCode::Abandoned, mpcabi_status_abandoned), "Abandoned");
    static_assert(sameValue(LastErrorCode::Closed, mpcabi_status_closed), "Closed");
    static_assert(sameValue(LastErrorCode::Remote, mpcabi_status_remote_error), "Remote");
} // namespace

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_last_error_code(void) noexcept
{
    return static_cast<mpcabi_status>(mpcabi::detail::lastErrorCode());
}

extern "C" MPCABI_API const char* MPCABI_CALL mpcabi_last_error_message(void) noexcept
{
    return mpcabi::detail::lastErrorMessage();
}

extern "C" MPCABI_API void MPCABI_CALL mpcabi_last_error_clear(void) noexcept
{
    mpcabi::detail::clearLastError();
}

extern "C" MPCABI_API const char* MPCABI_CALL mpcabi_status_string(const mpcabi_status status) noexcept
{
    switch (status)
    {
    case mpcabi_status_ok:
        return "mpcabi_status_ok";
    case mpcabi_status_invalid_argument:
        return "mpcabi_status_invalid_argument";
    case mpcabi_status_timeout:
        return "mpcabi_status_timeout";
    case mpcabi_status_invalid_name:
        return "mpcabi_status_invalid_name";
    case mpcabi_status_protocol_mismatch:
        return "mpcabi_status_protocol_mismatch";
    case mpcabi_status_exhausted:
        return "mpcabi_status_exhausted";
    case mpcabi_status_os_error:
        return "mpcabi_status_os_error";
    case mpcabi_status_runtime_error:
        return "mpcabi_status_runtime_error";
    case mpcabi_status_abandoned:
        return "mpcabi_status_abandoned";
    case mpcabi_status_closed:
        return "mpcabi_status_closed";
    case mpcabi_status_remote_error:
        return "mpcabi_status_remote_error";
    case mpcabi_status_force_32bit:
        break;
    }
    return "mpcabi_status_unknown";
}
