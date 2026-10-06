// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Fixed-size C string copy helpers for RPC wire fields.

#pragma once

#include <array>
#include <cstddef>
#include <mpcabi/rpc/error.hpp>

namespace mpcabi::detail
{

    /// Copies a NUL-terminated string into a fixed writable buffer and zero-fills the remainder.
    inline void copyCheckedCString(char* const destination, const std::size_t capacity, const char* const source,
                                   const char* const nullMessage, const char* const tooLongMessage)
    {
        if ((destination == nullptr) || (capacity == 0U) || (source == nullptr))
        {
            throw RpcError{nullMessage};
        }

        std::size_t index = 0U;
        while ((source[index] != '\0') && ((index + 1U) < capacity))
        {
            destination[index] = source[index];
            ++index;
        }
        if (source[index] != '\0')
        {
            throw RpcError{tooLongMessage};
        }
        destination[index] = '\0';
        for (++index; index < capacity; ++index)
        {
            destination[index] = '\0';
        }
    }

    /// Copies a NUL-terminated string into a fixed array and zero-fills the remainder.
    template <std::size_t TCapacity>
    void copyCheckedCString(std::array<char, TCapacity>& destination, const char* const source,
                            const char* const nullMessage, const char* const tooLongMessage)
    {
        copyCheckedCString(destination.data(), destination.size(), source, nullMessage, tooLongMessage);
    }

    /// Copies a diagnostic string into a fixed array without throwing, truncating if needed.
    template <std::size_t TCapacity>
    void copyTruncatedCString(std::array<char, TCapacity>& destination, const char* const source) noexcept
    {
        destination.fill('\0');
        if ((source == nullptr) || (TCapacity == 0U))
        {
            return;
        }

        std::size_t index = 0U;
        while ((source[index] != '\0') && ((index + 1U) < TCapacity))
        {
            destination[index] = source[index];
            ++index;
        }
    }

} // namespace mpcabi::detail
