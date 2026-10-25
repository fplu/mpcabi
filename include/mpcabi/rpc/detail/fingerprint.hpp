// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Signature fingerprints and callback type ids, both FNV-1a 64.

#pragma once

#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/detail/function_traits.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <tuple>
#include <type_traits>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    constexpr std::uint64_t FnvOffsetBasis = 14695981039346656037ULL;
    constexpr std::uint64_t FnvPrime = 1099511628211ULL;

    /// FNV-1a 64 step over the eight bytes of `value`, least significant first.
    constexpr std::uint64_t fnvMix(std::uint64_t hash, const std::uint64_t value) noexcept
    {
        for (unsigned int shift = 0U; shift < 64U; shift += 8U)
        {
            hash ^= (value >> shift) & 0xFFU;
            hash *= FnvPrime;
        }
        return hash;
    }

    /// What a fingerprint records of one result or parameter type.
    struct TypeFields final
    {
        /// IpcTypeTraits<T>::Kind; 0xFF for void.
        std::uint64_t kind;
        std::uint64_t size;
        std::uint64_t alignment;
        std::uint64_t pointer;
        std::uint64_t functionPointer;
        std::uint64_t floatingPoint;
    };

    /// The fields of `T` without its cv-qualifiers; void has size, alignment and flags 0.
    template <typename T>
    constexpr TypeFields typeFields() noexcept
    {
        using Type = std::remove_cv_t<T>;
        if constexpr (std::is_void_v<Type>)
        {
            return TypeFields{0xFFU, 0U, 0U, 0U, 0U, 0U};
        }
        else
        {
            constexpr bool pointer = std::is_pointer_v<Type>;
            constexpr bool functionPointer = pointer && std::is_function_v<std::remove_pointer_t<Type>>;
            return TypeFields{static_cast<std::uint64_t>(IpcTypeTraits<Type>::Kind),
                              sizeof(Type), // NOLINT(bugprone-sizeof-expression): a pointer type's size is meant
                              alignof(Type),
                              pointer ? 1U : 0U,
                              functionPointer ? 1U : 0U,
                              std::is_floating_point_v<Type> ? 1U : 0U};
        }
    }

    constexpr std::uint64_t mixTypeFields(std::uint64_t hash, const TypeFields& fields) noexcept
    {
        hash = fnvMix(hash, fields.kind);
        hash = fnvMix(hash, fields.size);
        hash = fnvMix(hash, fields.alignment);
        hash = fnvMix(hash, fields.pointer);
        hash = fnvMix(hash, fields.functionPointer);
        return fnvMix(hash, fields.floatingPoint);
    }

    template <typename TResult, typename TParameters>
    struct SignatureFingerprint;

    template <typename TResult, typename... TParameters>
    struct SignatureFingerprint<TResult, std::tuple<TParameters...>> final
    {
        static constexpr std::uint64_t compute() noexcept
        {
            std::uint64_t hash = fnvMix(FnvOffsetBasis, sizeof...(TParameters));
            hash = mixTypeFields(hash, typeFields<TResult>());
            ((hash = mixTypeFields(hash, typeFields<TParameters>())), ...);
            return (hash == 0U) ? 1U : hash;
        }
    };

    /// Fingerprint of the function pointer type `TFunction`: the arity, then the fields of the result and of each
    /// parameter in order. noexcept and cv-qualifiers do not change it; the types themselves do not enter it, so
    /// int* and char* match. Never 0.
    template <typename TFunction>
    constexpr std::uint64_t fingerprint() noexcept
    {
        using Traits = FunctionTraits<TFunction>;
        return SignatureFingerprint<typename Traits::Result, typename Traits::Parameters>::compute();
    }

    /// Type id of the callback wire name `name` (not null): FNV-1a 64 of its bytes, never 0, which a null callback
    /// argument carries.
    constexpr std::uint64_t callbackTypeId(const char* name) noexcept
    {
        std::uint64_t hash = FnvOffsetBasis;
        for (; *name != '\0'; ++name)
        {
            hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(*name));
            hash *= FnvPrime;
        }
        return (hash == 0U) ? 1U : hash;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
