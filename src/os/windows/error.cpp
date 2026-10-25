// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "../error_platform.hpp"

#include <mpcabi/os/error.hpp>
#include <string>
#include <windows.h>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    ErrorKind classifySystemError(const int nativeCode) noexcept
    {
        switch (nativeCode)
        {
        case ERROR_FILE_NOT_FOUND:
            return ErrorKind::NotFound;
        case ERROR_ALREADY_EXISTS:
            return ErrorKind::AlreadyExists;
        case ERROR_ACCESS_DENIED:
            return ErrorKind::AccessDenied;
        case ERROR_INVALID_NAME:
        case ERROR_BAD_PATHNAME:
            return ErrorKind::InvalidName;
        case ERROR_INVALID_PARAMETER:
            return ErrorKind::InvalidArgument;
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY:
        case ERROR_COMMITMENT_LIMIT:
        case ERROR_NO_SYSTEM_RESOURCES:
            return ErrorKind::Exhausted;
        case ERROR_INVALID_ADDRESS:
            return ErrorKind::AddressUnavailable;
        default:
            return ErrorKind::Other;
        }
    }

    void throwSystemError(const char* const operation, const int nativeCode, const ErrorKind kind)
    {
        throw Error{std::string{operation} + " failed with error " +
                        std::to_string(static_cast<unsigned long>(static_cast<DWORD>(nativeCode))),
                    kind, nativeCode};
    }

    void throwSystemError(const char* const operation)
    {
        const DWORD code = ::GetLastError();
        throwSystemError(operation, static_cast<int>(code), classifySystemError(static_cast<int>(code)));
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
