// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Conversions between integer addresses and pointers.

#pragma once

#include <cstdint>
#include <mpcabi/config.hpp>

namespace mpcabi::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Converts an integer virtual address to an object pointer, the library's only such conversion. Use it only for
    /// OS-provided addresses, fixed-address shared-memory windows and test fault addresses.
    template <typename TObject = void>
    TObject* pointerFromAddress(const std::uintptr_t address) noexcept
    {
        return reinterpret_cast<TObject*>(address); // NOLINT(performance-no-int-to-ptr)
    }

    /// Converts an object pointer to an integer virtual address, for use only as a process-local address token or a
    /// fixed-address mapping coordinate.
    template <typename TObject>
    std::uintptr_t addressFromPointer(TObject* const pointer) noexcept
    {
        return reinterpret_cast<std::uintptr_t>(pointer);
    }

    /// The same for a const object pointer.
    template <typename TObject>
    std::uintptr_t addressFromPointer(const TObject* const pointer) noexcept
    {
        return reinterpret_cast<std::uintptr_t>(pointer);
    }

    /// Returns a non-null pointer to use only as an ownership token.
    inline void* nonDereferenceableSentinel() noexcept
    {
        return pointerFromAddress<void>(1U);
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::detail
