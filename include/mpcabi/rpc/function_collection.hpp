// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// FunctionCollection, the functions a Server serves, and TypeRegistration, the callback types that IpcTypeTraits
/// init hooks declare.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/callback.hpp>
#include <mpcabi/rpc/detail/call_context.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/fingerprint.hpp>
#include <mpcabi/rpc/detail/function_traits.hpp>
#include <mpcabi/rpc/detail/stack.hpp>
#include <mpcabi/rpc/detail/stubs.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace mpcabi::rpc
{
    MPCABI_BEGIN_NAMESPACE

    class TypeRegistration;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Runs one bound function: reads its arguments from `arguments`, calls it, writes its result into `result`.
    using FunctionDispatch = void (*)(const FunctionBytes& function, SharedStack& arguments, SharedStack& result,
                                      CallContext* context);

    /// A function of a FunctionCollection.
    struct FunctionEntry final
    {
        std::array<char, MaxFunctionNameBytes> name;
        std::uint64_t fingerprint;
        FunctionBytes function;
        FunctionDispatch dispatch;
    };

    struct FunctionCollectionAccess;

    template <typename T, std::size_t... TIndexes>
    void callBound(const T function, CallReader& reader, CallWriter& writer, std::index_sequence<TIndexes...>)
    {
        using Traits = FunctionTraits<T>;
        using Parameters = typename Traits::Parameters;
        // Braces read the arguments in order.
        std::tuple<std::tuple_element_t<TIndexes, Parameters>...> arguments{
            readArgument<std::tuple_element_t<TIndexes, Parameters>>(reader)...};
        static_cast<void>(reader);
        if constexpr (std::is_void_v<typename Traits::Result>)
        {
            static_cast<void>(writer);
            std::apply(function, std::move(arguments));
        }
        else
        {
            writeArgument<typename Traits::Result>(writer, std::apply(function, std::move(arguments)));
        }
    }

    template <typename T>
    void dispatchBound(const FunctionBytes& function, SharedStack& arguments, SharedStack& result,
                       CallContext* const context)
    {
        CallReader reader{arguments, context};
        CallWriter writer{result, context};
        callBound(decodeFunction<T>(function), reader, writer, std::make_index_sequence<FunctionTraits<T>::Arity>{});
    }

    template <typename T, typename = void>
    struct HasInitHook : std::false_type
    {
    };

    template <typename T>
    struct HasInitHook<T, std::void_t<decltype(IpcTypeTraits<T>::init(std::declval<TypeRegistration&>()))>>
        : std::true_type
    {
    };

    template <typename T>
    void initializeType(TypeRegistration& types)
    {
        if constexpr (HasInitHook<T>::value)
        {
            IpcTypeTraits<T>::init(types);
        }
        else
        {
            static_cast<void>(types);
        }
    }

    /// Runs the IpcTypeTraits init hook of each type of `TTypes` that has one; what a hook throws leaves translated
    /// by rethrowAsRpcError().
    template <typename... TTypes>
    void initializeTypes(TypeRegistration& types, UseTypes<TTypes...> /*listed*/)
    {
        try
        {
            (initializeType<TTypes>(types), ...);
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
        static_cast<void>(types);
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail

namespace mpcabi::rpc
{
    MPCABI_BEGIN_NAMESPACE

    /// The callback types and wire names that IpcTypeTraits init hooks declare, for a FunctionCollection or a Client.
    class TypeRegistration final
    {
      public:
        /// Declares `name` as the wire name of the callback type `T`, a function pointer type. Declaring it again with
        /// the same name does nothing.
        /// \param name not null, shorter than MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES; copied
        /// \throws CallbackError (InvalidName) for a null or too long name
        /// \throws CallbackError (InvalidArgument) when `T` has another name, or `name` belongs to another type
        /// \throws CallbackError (Exhausted) beyond MPCABI_MAX_CALLBACK_TYPE_COUNT types
        template <typename T>
        void registerCallbackType(const char* const name)
        {
            static_assert(detail::IsFunctionPointer<T>, "a callback type is a function pointer type");
            try
            {
                if ((name == nullptr) || (std::char_traits<char>::length(name) >= MaxCallbackTypeNameBytes))
                {
                    detail::fail<CallbackError>(LastErrorCode::InvalidName,
                                                std::string{"a callback type name must not be null and must be "
                                                            "shorter than MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES = "} +
                                                    std::to_string(MaxCallbackTypeNameBytes) + " bytes");
                }
                const void* const type = &detail::TypeKey<T>::object;
                for (const Entry& entry : entries_)
                {
                    if ((entry.type == type) && (entry.name == name))
                    {
                        return;
                    }
                    if (entry.type == type)
                    {
                        detail::fail<CallbackError>(LastErrorCode::InvalidArgument,
                                                    "cannot declare callback type \"" + std::string{name} +
                                                        "\": the type is declared as \"" + entry.name + "\" already");
                    }
                    if (entry.name == name)
                    {
                        detail::fail<CallbackError>(LastErrorCode::InvalidArgument,
                                                    "callback type name \"" + std::string{name} +
                                                        "\" belongs to another type already");
                    }
                }
                if (entries_.size() >= MaxCallbackTypeCount)
                {
                    detail::fail<CallbackError>(LastErrorCode::Exhausted,
                                                "cannot declare callback type \"" + std::string{name} +
                                                    "\": MPCABI_MAX_CALLBACK_TYPE_COUNT = " +
                                                    std::to_string(MaxCallbackTypeCount) + " types are declared");
                }
                entries_.push_back(Entry{type, name});
            }
            catch (...)
            {
                detail::rethrowAsRpcError();
            }
        }

        /// Declares the wire name of `set` for `T`, as registerCallbackType() does, and adds the stubs of `set` to a
        /// Server whose FunctionCollection ran this init hook; a Client keeps the name only.
        /// \param set copied
        /// \throws CallbackError as registerCallbackType() does
        template <typename T, std::size_t TCount>
        void add(const CallbackStubSet<T, TCount>& set)
        {
            try
            {
                registerCallbackType<T>(set.record_.name.c_str());
                sets_.push_back(set.record_);
            }
            catch (...)
            {
                detail::rethrowAsRpcError();
            }
        }

      private:
        friend struct detail::CallbackAccess;

        struct Entry final
        {
            const void* type;
            std::string name;
        };

        std::vector<Entry> entries_;
        std::vector<detail::StubSetRecord> sets_;
    };

    /// The functions a Server serves, by name. The Server copies the collection, so later changes do not reach it.
    /// \snippet test_rpc_snippets.cpp server
    class FunctionCollection final
    {
      public:
        FunctionCollection() noexcept = default;

        /// Runs the IpcTypeTraits init hooks of `TTypes`.
        /// \throws CallbackError as TypeRegistration::registerCallbackType() does
        template <typename... TTypes>
        explicit FunctionCollection(const UseTypes<TTypes...> types)
        {
            detail::initializeTypes(types_, types);
        }

        /// Binds `function` under `name`, with its signature fingerprint: a call whose caller has another signature
        /// fails. A noexcept function matches a caller without noexcept, and the reverse. The first bind allocates
        /// the whole table (MPCABI_MAX_FUNCTION_COUNT entries). On failure the collection is unchanged.
        /// \param name not null, shorter than MPCABI_MAX_FUNCTION_NAME_BYTES, not starting with "__mpcabi_"; copied
        /// \param function not null
        /// \throws RpcError (InvalidName) for a null, too long or reserved name
        /// \throws RpcError (InvalidArgument) for a null function or a name bound already
        /// \throws RpcError (Exhausted) when MPCABI_MAX_FUNCTION_COUNT functions are bound, or memory runs out
        template <typename T>
        void bind(const char* const name, const T function)
        {
            static_assert(detail::IsFunctionPointer<T>, "bind() takes a function pointer");
            try
            {
                const std::size_t length = (name == nullptr) ? 0U : std::char_traits<char>::length(name);
                if ((name == nullptr) || (length >= MaxFunctionNameBytes))
                {
                    detail::fail<RpcError>(LastErrorCode::InvalidName,
                                           "a function name must not be null and must be shorter than "
                                           "MPCABI_MAX_FUNCTION_NAME_BYTES = " +
                                               std::to_string(MaxFunctionNameBytes) + " bytes");
                }
                if (std::strncmp(name, "__mpcabi_", 9U) == 0)
                {
                    detail::fail<RpcError>(LastErrorCode::InvalidName, "cannot bind function \"" + std::string{name} +
                                                                           "\": the prefix __mpcabi_ is reserved");
                }
                if (function == nullptr)
                {
                    detail::fail<RpcError>(LastErrorCode::InvalidArgument,
                                           "cannot bind function \"" + std::string{name} + "\": the pointer is null");
                }
                for (const detail::FunctionEntry& entry : entries_)
                {
                    if (std::strncmp(entry.name.data(), name, MaxFunctionNameBytes) == 0)
                    {
                        detail::fail<RpcError>(LastErrorCode::InvalidArgument,
                                               "function \"" + std::string{name} + "\" is bound already");
                    }
                }
                if (entries_.size() >= MaxFunctionCount)
                {
                    detail::fail<RpcError>(LastErrorCode::Exhausted,
                                           "cannot bind function \"" + std::string{name} +
                                               "\": MPCABI_MAX_FUNCTION_COUNT = " + std::to_string(MaxFunctionCount) +
                                               " functions are bound");
                }
                entries_.reserve(MaxFunctionCount);
                // Filled in place: no local variable may be sized by a limit such as MPCABI_MAX_FUNCTION_NAME_BYTES.
                detail::FunctionEntry& entry = entries_.emplace_back();
                mpcabi::detail::copyBytes(entry.name.data(), name, length + 1U);
                entry.fingerprint = detail::fingerprint<T>();
                entry.function = detail::encodeFunction(function);
                entry.dispatch = &detail::dispatchBound<T>;
            }
            catch (...)
            {
                detail::rethrowAsRpcError();
            }
        }

      private:
        friend struct detail::FunctionCollectionAccess;

        std::vector<detail::FunctionEntry> entries_;
        TypeRegistration types_;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc
