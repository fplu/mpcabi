// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Internal implementation helper. Not part of the public API.

#pragma once

#include <cstdint>

namespace mpcabi::detail
{

    /// Converts an integer virtual address to an object pointer at an unsafe boundary.
    ///
    /// This helper is the only project-level place where a numeric address is reinterpreted as a pointer.
    /// Callers may use it only for OS-provided addresses, fixed-address shared-memory windows, or test fault addresses.
    template <typename TObject = void>
    TObject* pointerFromAddress(const std::uintptr_t address) noexcept
    {
        return reinterpret_cast<TObject*>(address); // NOLINT(performance-no-int-to-ptr)
    }

    /// Converts an object pointer to an integer virtual address at an unsafe boundary.
    ///
    /// The value is used only as a process-local address token or fixed-address mapping coordinate.
    template <typename TObject>
    std::uintptr_t addressFromPointer(TObject* const pointer) noexcept
    {
        return reinterpret_cast<std::uintptr_t>(pointer);
    }

    /// Converts a const object pointer to an integer virtual address at an unsafe boundary.
    ///
    /// The value is used only as a process-local address token or fixed-address mapping coordinate.
    template <typename TObject>
    std::uintptr_t addressFromPointer(const TObject* const pointer) noexcept
    {
        return reinterpret_cast<std::uintptr_t>(pointer);
    }

    /// Returns a non-null sentinel pointer used only as an ownership token.
    ///
    /// The returned pointer must never be dereferenced.
    inline void* nonDereferenceableSentinel() noexcept
    {
        return pointerFromAddress<void>(1U);
    }

} // namespace mpcabi::detail
