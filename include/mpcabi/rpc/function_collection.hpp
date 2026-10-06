// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from function_collection.hpp.

#pragma once

#include <array>
#include <cstddef>
#include <cstring>
#include <mpcabi/rpc/detail/fixed_string.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/function_traits.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <tuple>
#include <type_traits>
#include <utility>

namespace mpcabi
{

    /// Dispatches one registered function pointer from request stack to response stack.
    using FunctionDispatch = void (*)(const FunctionBytes&, SharedStack&, SharedStack&, Runtime&);

    /// Stores one function binding.
    struct FunctionEntry final
    {
        /// NUL-terminated function name.
        std::array<char, MaxFunctionNameBytes> name;

        /// Raw bytes of the registered function pointer.
        FunctionBytes function;

        /// Type-specific dispatch function.
        FunctionDispatch dispatch;

        /// True when this entry is active.
        bool active;
    };

    /// Stores functions registered by a server.
    class FunctionCollection final
    {
      public:
        /// Creates an empty function collection.
        FunctionCollection() noexcept : registry_{}, entries_{}, count_{0U} {}

        /// Creates a collection and initializes all declared IPC types.
        template <typename... TTypes>
        explicit FunctionCollection(UseTypes<TTypes...> types) : registry_{}, entries_{}, count_{0U}
        {
            registry_.initialize(types);
        }

        /// Binds a non-null C-compatible function pointer to a portable name.
        /// Strong guarantee: on failure, the collection is unchanged.
        template <typename TFunction>
        void bind(const char* const name, TFunction function)
        {
            static_assert(std::is_pointer<TFunction>::value, "bound functions must be function pointers");
            if (name == nullptr)
            {
                throw RpcError{"function name is null"};
            }
            if (function == nullptr)
            {
                throw RpcError{"function pointer is null"};
            }
            if (count_ >= MaxFunctionCount)
            {
                throw RpcError{"too many bound functions"};
            }
            FunctionEntry entry{};
            detail::copyCheckedCString(entry.name, name, "function name is null", "function name is too long");
            if (containsName(entry.name.data()))
            {
                throw RpcError{"function name is already bound"};
            }
            entry.function = detail::encodeFunctionPointer(function);
            entry.dispatch = &dispatchFunction<TFunction>;
            entry.active = true;
            entries_[count_] = entry;
            ++count_;
        }

        /// Dispatches a registered function by name.
        void dispatch(const char* const name, SharedStack& arguments, SharedStack& result, Runtime& runtime) const
        {
            const FunctionEntry& entry = find(name);
            entry.dispatch(entry.function, arguments, result, runtime);
        }

        /// Returns the type registry used by this collection.
        TypeRegistry& registry() noexcept
        {
            return registry_;
        }

        /// Returns the type registry used by this collection.
        const TypeRegistry& registry() const noexcept
        {
            return registry_;
        }

      private:
        /// Returns true when an active function already uses this name.
        bool containsName(const char* const name) const noexcept
        {
            for (std::size_t index = 0U; index < count_; ++index)
            {
                if (entries_[index].active &&
                    (std::strncmp(entries_[index].name.data(), name, MaxFunctionNameBytes) == 0))
                {
                    return true;
                }
            }
            return false;
        }

        /// Finds a function entry by name.
        const FunctionEntry& find(const char* const name) const
        {
            for (std::size_t index = 0U; index < count_; ++index)
            {
                if (entries_[index].active &&
                    (std::strncmp(entries_[index].name.data(), name, MaxFunctionNameBytes) == 0))
                {
                    return entries_[index];
                }
            }
            throw RpcError{"function is not bound"};
        }

        /// Dispatches one function pointer using its concrete signature.
        template <typename TFunction>
        static void dispatchFunction(const FunctionBytes& functionBytes, SharedStack& arguments, SharedStack& result,
                                     Runtime& runtime)
        {
            using Traits = FunctionTraits<TFunction>;
            using ReturnType = typename Traits::ReturnType;
            TFunction function = detail::decodeFunctionPointer<TFunction>(functionBytes);
            CallReader reader{arguments, &runtime};
            CallWriter writer{result, &runtime};
            dispatchFunctionImpl<TFunction, ReturnType>(function, reader, writer,
                                                        std::make_index_sequence<Traits::Arity>{});
        }

        /// Invokes a concrete function after reading its arguments.
        template <typename TFunction, typename TReturn, std::size_t... TIndexes>
        static void dispatchFunctionImpl(TFunction function, CallReader& reader, CallWriter& writer,
                                         std::index_sequence<TIndexes...>)
        {
            using ArgsTuple = typename FunctionTraits<TFunction>::ArgsTuple;
            std::tuple<typename std::tuple_element<TIndexes, ArgsTuple>::type...> args{
                readArgument<typename std::tuple_element<TIndexes, ArgsTuple>::type>(reader)...};
            if constexpr (std::is_void<TReturn>::value)
            {
                static_cast<void>(std::apply(function, args));
            }
            else
            {
                const TReturn value = std::apply(function, args);
                writeArgument<TReturn>(writer, value);
            }
        }

        /// Registry containing initialized IPC type metadata.
        TypeRegistry registry_;

        /// Fixed function table.
        std::array<FunctionEntry, MaxFunctionCount> entries_;

        /// Number of active function entries.
        std::size_t count_;
    };

} // namespace mpcabi
