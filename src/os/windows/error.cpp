// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements Windows OS error reporting.

#include <mpcabi/os/error.hpp>

#include <windows.h>

#include <string>

namespace mpcabi::os
{

    /// \brief Implements throwSystemError.
    void throwSystemError(const char* const operation)
    {
        const unsigned long code = GetLastError();
        throw Error{std::string{operation} + " failed with error " + std::to_string(code)};
    }

} // namespace mpcabi::os
