// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements POSIX OS error reporting.

#include <mpcabi/os/error.hpp>

#include <cerrno>
#include <cstring>
#include <string>

namespace mpcabi::os
{

    /// \brief Implements throwSystemError.
    void throwSystemError(const char* const operation)
    {
        throw Error{std::string{operation} + " failed: " + std::strerror(errno)};
    }

} // namespace mpcabi::os
