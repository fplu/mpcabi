// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Internal implementation helper. Not part of the public API.

#pragma once

#include <array>
#include <cstddef>
#include <cstring>
#include <type_traits>

namespace mpcabi::detail
{

    /// Copies a byte representation between already validated memory ranges.
    inline void copyBytes(void* const destination, const void* const source, const std::size_t bytes) noexcept
    {
        static_cast<void>(std::memcpy(destination, source, bytes));
    }

    /// Fills an already validated memory range with zero bytes.
    inline void zeroBytes(void* const destination, const std::size_t bytes) noexcept
    {
        static_cast<void>(std::memset(destination, 0, bytes));
    }

    // NOLINTBEGIN(bugprone-multi-level-implicit-pointer-conversion, cppcoreguidelines-pro-type-reinterpret-cast)
    /// Encodes a function-pointer representation into a fixed byte array.
    ///
    /// C++ does not expose a portable arithmetic representation for function pointers. This project stores the object
    /// representation byte-for-byte and decodes it only inside the same process that registered the pointer.
    template <typename TFunction, std::size_t TBytes>
    std::array<unsigned char, TBytes> encodeFunctionPointerBytes(TFunction function) noexcept
    {
        static_assert(std::is_pointer<TFunction>::value, "function must be a pointer");
        static_assert(sizeof(TFunction) <= TBytes, "function pointer representation is too large");
        std::array<unsigned char, TBytes> bytes{};
        copyBytes(bytes.data(), static_cast<const void*>(&function),
                  sizeof(TFunction)); // NOLINT(bugprone-multi-level-implicit-pointer-conversion)
        return bytes;
    }

    /// Decodes a function-pointer representation previously encoded in the same process.
    template <typename TFunction, std::size_t TBytes>
    TFunction decodeFunctionPointerBytes(const std::array<unsigned char, TBytes>& bytes) noexcept
    {
        static_assert(std::is_pointer<TFunction>::value, "function must be a pointer");
        static_assert(sizeof(TFunction) <= TBytes, "function pointer representation is too large");
        TFunction function{};
        copyBytes(static_cast<void*>(&function), bytes.data(),
                  sizeof(TFunction)); // NOLINT(bugprone-multi-level-implicit-pointer-conversion)
        return function;
    }

    // NOLINTEND(bugprone-multi-level-implicit-pointer-conversion, cppcoreguidelines-pro-type-reinterpret-cast)

    /// Returns a live object stored in raw aligned storage.
    ///
    /// The caller must have constructed TObject in the storage with placement new and must control the object's
    /// lifetime.
    template <typename TObject, typename TStorage>
    TObject& objectFromRawStorage(TStorage& storage) noexcept
    {
        return *reinterpret_cast<TObject*>(&storage);
    }

} // namespace mpcabi::detail
