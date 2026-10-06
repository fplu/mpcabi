// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Advanced support API used by mpcabi.

#pragma once

#include <stdexcept>
#include <string_view>

namespace mpcabi::os
{

    /// Reports a low-level operating-system failure.
    class Error final : public std::runtime_error
    {
      public:
        /// Creates an OS error with a dynamic message.
        explicit Error(std::string_view message);
    };

    /// Throws an OS error using the current platform error code.
    [[noreturn]] void throwSystemError(const char* operation);

} // namespace mpcabi::os
