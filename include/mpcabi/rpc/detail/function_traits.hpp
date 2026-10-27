// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Result and parameter types of a function pointer type, noexcept or not, and the identity of a type in a module.

#pragma once

#include <cstddef>
#include <mpcabi/config.hpp>
#include <tuple>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Defined for function pointer types only.
    template <typename TFunction>
    struct FunctionTraits;

    template <typename TResult, typename... TParameters>
    struct FunctionTraits<TResult (*)(TParameters...)>
    {
        using Result = TResult;
        using Parameters = std::tuple<TParameters...>;
        static constexpr std::size_t Arity = sizeof...(TParameters);
        static constexpr bool IsNoexcept = false;

        /// The type rebuilt from its parts. MSVC instantiates a function template for decltype(&f), where f has a
        /// const pointer parameter, apart from the one for the same type spelled otherwise; class templates get one.
        using Canonical = TResult (*)(TParameters...);
    };

    template <typename TResult, typename... TParameters>
    struct FunctionTraits<TResult (*)(TParameters...) noexcept> : FunctionTraits<TResult (*)(TParameters...)>
    {
        static constexpr bool IsNoexcept = true;
        using Canonical = TResult (*)(TParameters...) noexcept;
    };

    /// Identity of a type in this module: the address of a writable object, which identical-code folding never
    /// merges.
    template <typename T>
    struct TypeKey final
    {
        static inline char object = 0;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
