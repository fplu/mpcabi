// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Calls whose arguments the caller writes itself: ManualCall, Client::getManual() and its ManualFunction, and the
/// server-side readers currentStackPointer() and currentCString().

#pragma once

#include <cstddef>
#include <cstring>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/callback.hpp>
#include <mpcabi/rpc/client.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/client_core.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/fingerprint.hpp>
#include <mpcabi/rpc/detail/stack.hpp>
#include <mpcabi/rpc/detail/trampolines.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <string>
#include <type_traits>
#include <utility>

namespace mpcabi::rpc
{
    MPCABI_BEGIN_NAMESPACE

    /// One call of a server function whose arguments the caller writes: push data into the call's stack, then pass
    /// the addresses the pushes returned, and other values, to invoke(). The server function takes them as its
    /// parameters and reads the data with currentStackPointer() or currentCString().
    /// \par Thread safety
    /// Only the thread that constructed it may use it.
    /// \par Lifetime
    /// It keeps no Client open: once the Client is closed, invoke() fails with TransportError (Closed).
    /// \snippet test_rpc_snippets.cpp manual
    template <typename TResult>
    class ManualCall final
    {
      public:
        /// A call of the server function `name` on the connection of `client`.
        /// \param client an open Client
        /// \param name shorter than MPCABI_MAX_FUNCTION_NAME_BYTES; kept by pointer, so it must outlive the ManualCall
        /// \throws RpcError (InvalidName) for a null or too long name
        /// \throws TransportError (Closed) for an empty or closed Client
        ManualCall(Client& client, const char* const name) : ManualCall{client.core_, name} {}

        ManualCall(const ManualCall&) = delete;
        ManualCall& operator=(const ManualCall&) = delete;
        ManualCall(ManualCall&&) = delete;
        ManualCall& operator=(ManualCall&&) = delete;

        /// CallWriter::push(): copies `value` into the data of the call's stack.
        template <typename T>
        RemoteStackAddress<T> push(const T& value)
        {
            return detail::translateErrors([&] { return writer_.push(value); });
        }

        /// CallWriter::pushArray().
        template <typename T>
        RemoteStackAddress<T> pushArray(const T* const values, const std::size_t count)
        {
            return detail::translateErrors([&] { return writer_.pushArray(values, count); });
        }

        /// Copies `text` with its terminator into the data of the call's stack, for currentCString().
        /// \throws StackError (InvalidArgument) for a null `text`
        /// \throws StackError (Exhausted) when the stack has no room
        RemoteStackAddress<char> pushCString(const char* const text)
        {
            return detail::translateErrors(
                [&]
                {
                    if (text == nullptr)
                    {
                        throw StackError{LastErrorCode::InvalidArgument, "pushCString() got a null string"};
                    }
                    return writer_.pushArray(text, std::strlen(text) + 1U);
                });
        }

        /// Reserves `count` elements in the data of the call's stack for the server function to fill; once the call
        /// succeeded, they are copied to `destination`.
        /// \param destination room for `count` elements; may be null when `count` is 0
        /// \param count elements
        /// \throws StackError (InvalidArgument) for a null `destination` and a `count` above 0
        /// \throws StackError (Exhausted) when the stack has no room, or beyond 16 copy-backs
        template <typename T>
        RemoteStackAddress<T> pushOutput(T* const destination, const std::size_t count)
        {
            return detail::translateErrors(
                [&]
                {
                    const RemoteStackAddress<T> address = writer_.pushUninitialized<T>(count);
                    writer_.copyBackOnReturn(destination, address);
                    return address;
                });
        }

        /// CallWriter::pushUninitialized().
        template <typename T>
        RemoteStackAddress<T> pushUninitialized(const std::size_t count)
        {
            return detail::translateErrors([&] { return writer_.pushUninitialized<T>(count); });
        }

        /// CallWriter::pushContainer().
        template <typename TContainer>
        auto pushContainer(const TContainer& container)
        {
            return detail::translateErrors([&] { return writer_.pushContainer(container); });
        }

        /// CallWriter::pushRange().
        template <typename TIterator>
        auto pushRange(const TIterator& first, const TIterator& last)
        {
            return detail::translateErrors([&] { return writer_.pushRange(first, last); });
        }

        /// CallWriter::pointer(): the pushed data at `address`.
        template <typename T>
        T* pointer(const RemoteStackAddress<T> address)
        {
            return detail::translateErrors([&] { return writer_.pointer(address); });
        }

        /// The writer of the call's stack, for IpcTypeTraits adapters.
        CallWriter& writer() noexcept
        {
            return writer_;
        }

        /// CallWriter::resolveCallback().
        template <typename T>
        [[nodiscard]] T resolveCallback(const T localFunction) const
        {
            return detail::translateErrors([&] { return writer_.resolveCallback(localFunction); });
        }

        /// CallWriter::tryResolveCallback().
        template <typename T>
        [[nodiscard]] bool tryResolveCallback(const T localFunction, T& remoteFunction) const noexcept
        {
            return writer_.tryResolveCallback(localFunction, remoteFunction);
        }

        /// Calls the server function with `arguments`, written after the pushed data the way IpcTypeTraits says, and
        /// with the signature fingerprint of TResult (*)(decayed argument types). Then it applies the copy-backs and
        /// reads the result. Whatever the outcome, the stack and its copy-backs are empty afterwards, so the next
        /// invoke() needs pushes of its own.
        /// \return the result of the server function
        /// \throws what a call through a pointer of Client::get() throws, and what the IpcTypeTraits of the arguments
        /// and the result throw
        /// \par Blocking
        /// Until the server function returned, without timeout; a thread's first call also sets up its link.
        template <typename... TArguments, typename TReturned = TResult,
                  std::enable_if_t<!std::is_void_v<TReturned>, int> = 0>
        [[nodiscard]] TResult invoke(const TArguments&... arguments)
        {
            return run<std::decay_t<TArguments>...>(arguments...);
        }

        /// invoke() of a server function without result.
        template <typename... TArguments, typename TReturned = TResult,
                  std::enable_if_t<std::is_void_v<TReturned>, int> = 0>
        void invoke(const TArguments&... arguments)
        {
            run<std::decay_t<TArguments>...>(arguments...);
        }

      private:
        template <typename, typename>
        friend class ManualFunction;

        ManualCall(std::shared_ptr<detail::ClientCore> core, const char* const name)
            : target_{detail::manualTarget(std::move(core), name)},
              lease_{detail::acquireCallStacks(*target_.connection)},
              writer_{lease_.stacks().arguments, target_.context}
        {
        }

        template <typename... TWire>
        TResult run(const TWire&... arguments)
        {
            detail::CallStacks& stacks = lease_.stacks();
            try
            {
                (writeArgument<TWire>(writer_, arguments), ...);
                const detail::RequestHead head{detail::MessageKind::FunctionCall,
                                               target_.name,
                                               nullptr,
                                               0U,
                                               detail::fingerprint<TResult (*)(TWire...)>(),
                                               nullptr,
                                               0U,
                                               (writer_.copyBackCount() != 0U) ? detail::MessageCopyBack : 0U};
                detail::call(*target_.connection, head, stacks.arguments, stacks);
                writer_.applyCopyBacks(stacks.returnedArguments);
                reset();
                if constexpr (std::is_void_v<TResult>)
                {
                    return;
                }
                else
                {
                    CallReader reader{stacks.result, target_.context};
                    return readArgument<TResult>(reader);
                }
            }
            catch (...)
            {
                reset();
                detail::rethrowAsRpcError();
            }
        }

        void reset() noexcept
        {
            lease_.stacks().arguments.clear();
            writer_.clearCopyBacks();
        }

        detail::TrampolineTarget target_;
        detail::CallStacksLease lease_;
        CallWriter writer_;
    };

    /// What Client::getManual() returns: a function that runs its encoder with a new ManualCall for each call.
    template <typename T, typename TEncoder>
    class ManualFunction;

    /// A ManualFunction whose failed calls throw.
    /// \par Thread safety
    /// Any thread may call it, also at once, when the encoder allows that.
    /// \par Lifetime
    /// It holds no reference to its Client.
    template <typename TResult, typename... TParameters, typename TEncoder>
    class ManualFunction<TResult (*)(TParameters...), TEncoder> final
    {
      public:
        /// Runs `encoder(call, parameters...)` with a new ManualCall<TResult> `call` and returns what it returns.
        /// \throws TransportError (Closed) once the Client is closed or gone, what ManualCall throws, and what the
        /// encoder throws
        TResult operator()(TParameters... parameters) const
        {
            ManualCall<TResult> call{core_.lock(), name_};
            return encoder_(call, parameters...);
        }

      private:
        friend class Client;

        ManualFunction(std::weak_ptr<detail::ClientCore> core, const char* const name, TEncoder encoder)
            : core_{std::move(core)}, name_{name}, encoder_{std::move(encoder)}
        {
        }

        std::weak_ptr<detail::ClientCore> core_;

        /// Interned in the core, which outlives every use of it.
        const char* name_;

        TEncoder encoder_;
    };

    /// A ManualFunction whose failed calls record the failure as the last error and return what its stand-in returns,
    /// else what a call through Client::get() returns.
    /// \par Thread safety
    /// Any thread may call it, also at once, when the encoder allows that.
    /// \par Lifetime
    /// It holds no reference to its Client: once the Client is closed or gone, a call fails with Closed.
    template <typename TResult, typename... TParameters, typename TEncoder>
    class ManualFunction<TResult (*)(TParameters...) noexcept, TEncoder> final
    {
      public:
        /// Runs `encoder(call, parameters...)` with a new ManualCall<TResult> `call` and returns what it returns.
        TResult operator()(TParameters... parameters) const noexcept
        {
            try
            {
                ManualCall<TResult> call{core_.lock(), name_};
                return encoder_(call, parameters...);
            }
            catch (...)
            {
                const LastErrorCode code = detail::recordFailure();
                return detail::standInResult(standIn_, code, parameters...);
            }
        }

      private:
        friend class Client;

        using Function = TResult (*)(TParameters...) noexcept;

        ManualFunction(std::weak_ptr<detail::ClientCore> core, const char* const name, TEncoder encoder,
                       const Function standIn)
            : core_{std::move(core)}, name_{name}, encoder_{std::move(encoder)}, standIn_{standIn}
        {
        }

        std::weak_ptr<detail::ClientCore> core_;

        /// Interned in the core, which outlives every use of it.
        const char* name_;

        TEncoder encoder_;

        /// Null for none.
        Function standIn_;
    };

    template <typename T, typename TEncoder>
    ManualFunction<T, TEncoder> Client::getManual(const char* const name, TEncoder encoder)
    {
        static_assert(detail::IsFunctionPointer<T>, "getManual<T>() takes a function pointer type");
        const char* const interned = detail::internFunctionName(core_.get(), name);
        if constexpr (detail::FunctionTraits<T>::IsNoexcept)
        {
            return ManualFunction<T, TEncoder>{core_, interned, std::move(encoder), nullptr};
        }
        else
        {
            return ManualFunction<T, TEncoder>{core_, interned, std::move(encoder)};
        }
    }

    template <typename T, typename TEncoder>
    ManualFunction<T, TEncoder> Client::getManual(const char* const name, TEncoder encoder, const T standIn)
    {
        static_assert(detail::IsFunctionPointer<T>, "getManual<T>() takes a function pointer type");
        static_assert(detail::FunctionTraits<T>::IsNoexcept,
                      "a stand-in takes over the failed calls of a noexcept function pointer: declare T noexcept");
        const char* const interned = detail::internFunctionName(core_.get(), name);
        return ManualFunction<T, TEncoder>{core_, interned, std::move(encoder), standIn};
    }

    /// Inside a server function: the data at `address` in the arguments of its call, where the caller pushed it
    /// (ManualCall::push() and the other push forms). The server function may change it; a copy-back carries the
    /// change to the caller.
    /// \return a pointer valid until the server function returns
    /// \throws StackError (RuntimeError) outside a server function
    /// \throws StackError (InvalidArgument) when `address` lies outside the data of the call or is misaligned for T
    /// \par Trust
    /// The data is as the caller wrote it ("SECURITY.md, Trust model").
    template <typename T>
    T* currentStackPointer(const RemoteStackAddress<T> address)
    {
        return detail::translateErrors(
            [address]
            {
                detail::SharedStack* const arguments = detail::currentArguments();
                if (arguments == nullptr)
                {
                    throw StackError{LastErrorCode::RuntimeError,
                                     "currentStackPointer() runs outside a server function"};
                }
                return arguments->unsafePointer<T>(detail::StackOffset{address.offset()}, address.count());
            });
    }

    /// currentStackPointer() of a C string that ManualCall::pushCString() pushed.
    /// \return the string, whose last element is its terminator
    /// \throws StackError (InvalidArgument) when `address` has no element or its last one is not '\0', and what
    /// currentStackPointer() throws
    /// \snippet test_rpc_snippets.cpp manual server
    inline const char* currentCString(const RemoteStackAddress<char> address)
    {
        return detail::translateErrors(
            [address]
            {
                if (address.count() == 0U)
                {
                    throw StackError{LastErrorCode::InvalidArgument, "currentCString() got an address of 0 bytes"};
                }
                const char* const text = currentStackPointer(address);
                if (text[address.count() - 1U] != '\0')
                {
                    throw StackError{LastErrorCode::InvalidArgument,
                                     "the string of " + std::to_string(address.count()) + " bytes at offset " +
                                         std::to_string(address.offset()) + " does not end with its terminator"};
                }
                return text;
            });
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc
