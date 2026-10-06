// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from manual_call.hpp.

#pragma once

#include <array>
#include <cstddef>
#include <initializer_list>
#include <mpcabi/rpc/detail/fixed_string.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/function_traits.hpp>
#include <mpcabi/rpc/runtime.hpp>
#include <mpcabi/rpc/stack.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <type_traits>
#include <utility>

namespace mpcabi
{

    /// Returns a pointer to data addressed inside the currently dispatched RPC argument stack.
    template <typename TType>
    TType* currentStackPointer(const RemoteStackAddress<TType> address)
    {
        Runtime* const runtime = Runtime::current();
        if (runtime == nullptr)
        {
            throw StackError{"no current RPC runtime"};
        }
        return runtime->currentStackPointer(address);
    }

    /// Owns one manual low-level call frame until it is invoked or discarded.
    template <typename TReturn>
    class ManualCall final
    {
      public:
        /// Creates a manual call bound to one runtime and function name.
        ManualCall(Runtime& runtime, const char* const functionName)
            : runtime_{runtime}, functionName_{}, arguments_{runtime.stackBytes()}, writer_{arguments_, &runtime},
              checkpoint_{arguments_.checkpoint()}
        {
            detail::copyCheckedCString(functionName_, functionName, "invalid manual call function name",
                                       "manual call function name is too long");
        }

        ManualCall(const ManualCall&) = delete;
        ManualCall& operator=(const ManualCall&) = delete;

        /// Pushes one value to the outgoing stack and returns its remote stack address.
        template <typename TType>
        RemoteStackAddress<TType> push(const TType& value)
        {
            return writer_.push(value);
        }

        /// Pushes contiguous values to the outgoing stack and returns their remote stack address.
        template <typename TType>
        RemoteStackAddress<TType> push(const TType* const values, const std::size_t count)
        {
            return writer_.push(values, count);
        }

        /// Allocates contiguous outgoing stack storage without copying caller bytes into the request.
        template <typename TType>
        RemoteStackAddress<TType> pushUninitialized(const std::size_t count)
        {
            return writer_.pushUninitialized<TType>(count);
        }

        /// Pushes a contiguous container to the outgoing stack and returns its remote stack address.
        template <typename TContainer>
        auto pushContainer(const TContainer& container)
            -> RemoteStackAddress<typename std::remove_const<typename TContainer::value_type>::type>
        {
            return writer_.pushContainer(container);
        }

        /// Pushes an iterator range to the outgoing stack and returns its remote stack address.
        template <typename TIterator>
        auto pushRange(TIterator first, TIterator last)
            -> RemoteStackAddress<typename std::remove_cv<typename std::iterator_traits<TIterator>::value_type>::type>
        {
            return writer_.pushRange(first, last);
        }

        /// Returns a mutable pointer to data already pushed to the local outgoing stack.
        template <typename TType>
        TType* pointer(const RemoteStackAddress<TType> address)
        {
            return writer_.pointer(address);
        }

        /// Gives direct access to the writer used by higher-level traits.
        CallWriter& writer() noexcept
        {
            return writer_;
        }

        /// Non-throwing form of resolveCallback().
        template <typename TCallback>
        bool tryResolveCallback(TCallback localFunction, TCallback& remoteFunction) const noexcept
        {
            return writer_.tryResolveCallback(localFunction, remoteFunction);
        }

        /// Resolves a registered local callback/function pointer to its peer-local function pointer.
        template <typename TCallback>
        TCallback resolveCallback(TCallback localFunction) const
        {
            return writer_.resolveCallback(localFunction);
        }

        /// Serializes explicit wire arguments, performs the remote call, then restores the local stack cursor.
        template <typename... TWireArgs>
        TReturn invoke(const TWireArgs&... wireArgs)
        {
            const typename SharedStack::Checkpoint restorePoint = checkpoint_;
            detail::RuntimeContextGuard runtimeGuard{runtime_};
            try
            {
                static_cast<void>(std::initializer_list<int>{(writeArgument<TWireArgs>(writer_, wireArgs), 0)...});
                if constexpr (std::is_void<TReturn>::value)
                {
                    runtime_.callFunction<void>(functionName_.data(), arguments_, writer_);
                    arguments_.restore(restorePoint);
                    return;
                }
                else
                {
                    const TReturn value = runtime_.callFunction<TReturn>(functionName_.data(), arguments_, writer_);
                    arguments_.restore(restorePoint);
                    return value;
                }
            }
            catch (...)
            {
                arguments_.restore(restorePoint);
                throw;
            }
        }

      private:
        /// Runtime used to send the call.
        Runtime& runtime_;

        /// Bound function name.
        std::array<char, MaxFunctionNameBytes> functionName_;

        /// Outgoing argument stack.
        SharedStack arguments_;

        /// Writer used to serialize stack values and wire arguments.
        CallWriter writer_;

        /// Stack position restored after every invoke.
        SharedStack::Checkpoint checkpoint_;
    };

    /// Callable low-level remote function with user-controlled argument serialization.
    template <typename TFunction, typename TEncoder>
    class ManualRemoteFunction;

    template <typename TReturn, typename... TArgs, typename TEncoder>
    class ManualRemoteFunction<TReturn (*)(TArgs...), TEncoder> final
    {
      public:
        /// Creates a callable manual remote function.
        ManualRemoteFunction(Runtime& runtime, const char* const functionName, TEncoder encoder)
            : runtime_{&runtime}, functionName_{}, encoder_{std::move(encoder)}
        {
            detail::copyCheckedCString(functionName_, functionName, "invalid manual remote function name",
                                       "manual remote function name is too long");
        }

        /// Invokes the encoder with a manual-call handle followed by the public call arguments.
        TReturn operator()(TArgs... args)
        {
            if (runtime_ == nullptr)
            {
                throw RpcError{"manual remote function is not bound"};
            }
            ManualCall<TReturn> call{*runtime_, functionName_.data()};
            if constexpr (std::is_void<TReturn>::value)
            {
                encoder_(call, args...);
                return;
            }
            else
            {
                return encoder_(call, args...);
            }
        }

      private:
        /// Runtime used to send calls.
        Runtime* runtime_;

        /// Bound function name.
        std::array<char, MaxFunctionNameBytes> functionName_;

        /// User-provided serializer/invoker.
        TEncoder encoder_;
    };

} // namespace mpcabi
