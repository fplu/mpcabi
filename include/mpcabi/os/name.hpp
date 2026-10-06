// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Advanced support API used by mpcabi.

#pragma once

#include <cstddef>

namespace mpcabi::os
{

    /// Maximum byte count for a user-supplied IPC object name, including its terminating null byte.
    constexpr std::size_t MaxObjectNameBytes = 96U;

    /// Returns true when a character is allowed in a portable named shared object.
    inline bool isPortableObjectNameCharacter(const char value) noexcept
    {
        return ((value >= 'a') && (value <= 'z')) || ((value >= 'A') && (value <= 'Z')) ||
               ((value >= '0') && (value <= '9')) || (value == '.') || (value == '_') || (value == '-');
    }

    /// Returns true when a user-supplied IPC object name is accepted by the project policy.
    inline bool isValidObjectName(const char* const name) noexcept
    {
        if ((name == nullptr) || (name[0U] == '\0'))
        {
            return false;
        }
        std::size_t index = 0U;
        while (name[index] != '\0')
        {
            if ((index + 1U) >= MaxObjectNameBytes)
            {
                return false;
            }
            if (!isPortableObjectNameCharacter(name[index]))
            {
                return false;
            }
            ++index;
        }
        return true;
    }

} // namespace mpcabi::os
