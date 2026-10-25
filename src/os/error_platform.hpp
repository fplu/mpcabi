// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#pragma once

#include <mpcabi/config.hpp>
#include <mpcabi/os/error.hpp>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    /// Kind of an errno (POSIX) or GetLastError() (Windows) value.
    ErrorKind classifySystemError(int nativeCode) noexcept;

    /// Throws Error "<operation> failed..." for `nativeCode`, reported as `kind`.
    [[noreturn]] void throwSystemError(const char* operation, int nativeCode, ErrorKind kind);

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
