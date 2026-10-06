// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from function_traits.hpp.

#pragma once

#include <tuple>
#include <type_traits>

namespace mpcabi
{

    /// Extracts return and argument information from a function type.
    template <typename TFunction>
    struct FunctionTraits;

    /// Extracts return and argument information from a function pointer type.
    template <typename TReturn, typename... TArgs>
    struct FunctionTraits<TReturn (*)(TArgs...)>
    {
        /// Function return type.
        using ReturnType = TReturn;

        /// Tuple containing the function argument types.
        using ArgsTuple = std::tuple<TArgs...>;

        /// Number of function arguments.
        static constexpr std::size_t Arity = sizeof...(TArgs);
    };

    /// Extracts return and argument information from a noexcept function pointer type.
    template <typename TReturn, typename... TArgs>
    struct FunctionTraits<TReturn (*)(TArgs...) noexcept>
    {
        /// Function return type.
        using ReturnType = TReturn;

        /// Tuple containing the function argument types.
        using ArgsTuple = std::tuple<TArgs...>;

        /// Number of function arguments.
        static constexpr std::size_t Arity = sizeof...(TArgs);
    };

    /// Extracts return and argument information from a function type.
    template <typename TReturn, typename... TArgs>
    struct FunctionTraits<TReturn(TArgs...)>
    {
        /// Function return type.
        using ReturnType = TReturn;

        /// Tuple containing the function argument types.
        using ArgsTuple = std::tuple<TArgs...>;

        /// Number of function arguments.
        static constexpr std::size_t Arity = sizeof...(TArgs);
    };

} // namespace mpcabi
