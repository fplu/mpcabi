// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements common OS error state.

#include <mpcabi/os/error.hpp>

#include <string>

namespace mpcabi::os
{

    /// \brief Implements Error::Error.
    Error::Error(const std::string_view message) : std::runtime_error{std::string{message}} {}

} // namespace mpcabi::os
