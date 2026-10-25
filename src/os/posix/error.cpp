// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "../error_platform.hpp"

#include <cerrno>
#include <cstring>
#include <mpcabi/os/error.hpp>
#include <string>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    ErrorKind classifySystemError(const int nativeCode) noexcept
    {
        switch (nativeCode)
        {
        case ENOENT:
            return ErrorKind::NotFound;
        case EEXIST:
            return ErrorKind::AlreadyExists;
        case EACCES:
        case EPERM:
            return ErrorKind::AccessDenied;
        case ENAMETOOLONG:
            return ErrorKind::InvalidName;
        case EINVAL:
            return ErrorKind::InvalidArgument;
        case ENOSPC:
        case ENOMEM:
        case EMFILE:
        case ENFILE:
            return ErrorKind::Exhausted;
        case ENOSYS:
        case EOPNOTSUPP: // also ENOTSUP on Linux
            return ErrorKind::Unsupported;
        default:
            return ErrorKind::Other;
        }
    }

    void throwSystemError(const char* const operation, const int nativeCode, const ErrorKind kind)
    {
        throw Error{std::string{operation} + " failed: " + std::strerror(nativeCode) + " (errno " +
                        std::to_string(nativeCode) + ")",
                    kind, nativeCode};
    }

    void throwSystemError(const char* const operation)
    {
        const int code = errno;
        throwSystemError(operation, code, classifySystemError(code));
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
