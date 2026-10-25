// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <mpcabi/os/error.hpp>
#include <string>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    Error::Error(const std::string_view message) : Error{message, ErrorKind::Other, 0} {}

    Error::Error(const std::string_view message, const ErrorKind kind, const int nativeCode)
        : std::runtime_error{std::string{message}}, kind_{kind}, nativeCode_{nativeCode}
    {
    }

    ErrorKind Error::kind() const noexcept
    {
        return kind_;
    }

    int Error::nativeCode() const noexcept
    {
        return nativeCode_;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
