// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// The compiled side of rpc::Client: its core, opaque to the header, and the functions the header calls.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/callback.hpp>
#include <mpcabi/rpc/detail/call_context.hpp>
#include <mpcabi/rpc/detail/function_traits.hpp>
#include <mpcabi/rpc/function_collection.hpp>
#include <mpcabi/rpc/options.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <tuple>
#include <type_traits>
#include <utility>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// The state of one Client, which its handle, its function pointers and the calls in progress share.
    class ClientCore;

    struct TrampolineTarget;

    /// A callback handler of a Client with its type erased. The module that registers it creates and destroys it.
    class HandlerBox final
    {
      public:
        /// Reads the arguments, calls the handler and writes its result.
        using Dispatch = void (*)(void* handler, CallbackCall& call, CallReader& reader, CallWriter& writer);
        using Destroy = void (*)(void* handler) noexcept;

        HandlerBox() noexcept = default;

        HandlerBox(void* const handler, const Dispatch dispatch, const Destroy destroy) noexcept
            : handler_{handler}, dispatch_{dispatch}, destroy_{destroy}
        {
        }

        ~HandlerBox()
        {
            reset();
        }

        HandlerBox(const HandlerBox&) = delete;
        HandlerBox& operator=(const HandlerBox&) = delete;

        HandlerBox(HandlerBox&& other) noexcept
            : handler_{std::exchange(other.handler_, nullptr)}, dispatch_{other.dispatch_}, destroy_{other.destroy_}
        {
        }

        HandlerBox& operator=(HandlerBox&& other) noexcept
        {
            if (this != &other)
            {
                reset();
                handler_ = std::exchange(other.handler_, nullptr);
                dispatch_ = other.dispatch_;
                destroy_ = other.destroy_;
            }
            return *this;
        }

        void run(CallbackCall& call, CallReader& reader, CallWriter& writer) const
        {
            dispatch_(handler_, call, reader, writer);
        }

      private:
        void reset() noexcept
        {
            if (handler_ != nullptr)
            {
                destroy_(std::exchange(handler_, nullptr));
            }
        }

        void* handler_ = nullptr;
        Dispatch dispatch_ = nullptr;
        Destroy destroy_ = nullptr;
    };

    template <typename THandler, typename TResult, typename TParameters>
    struct IsHandlerOf;

    template <typename THandler, typename TResult, typename... TParameters>
    struct IsHandlerOf<THandler, TResult, std::tuple<TParameters...>>
        : std::is_invocable_r<TResult, THandler&, CallbackCall&, TParameters...>
    {
    };

    /// Whether `THandler` can handle callbacks of type `T`: handler(CallbackCall&, parameters of T...).
    template <typename THandler, typename T>
    inline constexpr bool IsHandler =
        IsHandlerOf<THandler, typename FunctionTraits<T>::Result, typename FunctionTraits<T>::Parameters>::value;

#if defined(_MSC_VER)
#pragma warning(push)
// A handler that always throws makes the write of its result unreachable once inlined (C4702 under /O2).
#pragma warning(disable : 4702)
#endif
    template <typename T, typename THandler, std::size_t... TIndexes>
    void callHandler(THandler& handler, CallbackCall& call, CallReader& reader, CallWriter& writer,
                     std::index_sequence<TIndexes...> /*indexes*/)
    {
        using Traits = FunctionTraits<T>;
        using Parameters = typename Traits::Parameters;
        // Braces read the arguments in order.
        std::tuple<std::tuple_element_t<TIndexes, Parameters>...> arguments{
            readArgument<std::tuple_element_t<TIndexes, Parameters>>(reader)...};
        static_cast<void>(reader);
        static_cast<void>(arguments);
        if constexpr (std::is_void_v<typename Traits::Result>)
        {
            static_cast<void>(writer);
            handler(call, std::move(std::get<TIndexes>(arguments))...);
        }
        else
        {
            writeArgument<typename Traits::Result>(writer, handler(call, std::move(std::get<TIndexes>(arguments))...));
        }
    }

    template <typename T, typename THandler>
    void dispatchHandler(void* const handler, CallbackCall& call, CallReader& reader, CallWriter& writer)
    {
        callHandler<T>(*static_cast<THandler*>(handler), call, reader, writer,
                       std::make_index_sequence<FunctionTraits<T>::Arity>{});
    }
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    template <typename THandler>
    void destroyHandler(void* const handler) noexcept
    {
        delete static_cast<THandler*>(handler);
    }

    /// `handler`, a handler of callbacks of type `T`, moved or copied into a box.
    template <typename T, typename THandler>
    HandlerBox makeHandler(THandler&& handler)
    {
        using Stored = std::decay_t<THandler>;
        return HandlerBox{new Stored(std::forward<THandler>(handler)), &dispatchHandler<T, Stored>,
                          &destroyHandler<Stored>};
    }

    /// connect(): connects to `endpoint` with `options` and keeps the callback type names of `types`. Throws what
    /// connect() documents.
    MPCABI_API std::shared_ptr<ClientCore> connectClient(const char* endpoint, const ConnectOptions& options,
                                                         const TypeRegistration& types);

    MPCABI_API void closeClient(ClientCore& core) noexcept;
    MPCABI_API bool isClientOpen(const ClientCore& core) noexcept;
    MPCABI_API void releaseClientThread(ClientCore& core) noexcept;
    MPCABI_API rpc::ClientStats clientStats(const ClientCore& core) noexcept;

    /// Client::getManual(): `name` interned in `core` for the life of the core. Throws RpcError InvalidName for a null
    /// or too long name, and TransportError Closed when `core` is null or closed.
    MPCABI_API const char* internFunctionName(ClientCore* core, const char* name);

    /// ManualCall: what a call of function `name` on `core` uses, `core` pinned. Throws TransportError Closed when
    /// `core` is null or not open, and RpcError InvalidName for a null or too long name.
    MPCABI_API TrampolineTarget manualTarget(std::shared_ptr<ClientCore> core, const char* name);

    /// A registration of a callback handler with the server.
    struct Registration final
    {
        /// The server's stub.
        FunctionBytes stub;

        /// Never reused by the core.
        std::uint64_t objectId;
    };

    /// Client::registerCallback(): registers `handler` for the callback type of `typeKey`, whose signature fingerprint
    /// is `signature`, under `name`, paired with `localFunction` unless it is null. Throws what registerCallback()
    /// documents; `handler` is destroyed outside library locks on failure.
    MPCABI_API Registration registerCallback(ClientCore* core, const char* name, const void* typeKey,
                                             std::uint64_t signature, const FunctionBytes* localFunction,
                                             HandlerBox handler);

    /// Client::unregisterCallback(): unregisters the registration whose stub or paired local function `callback` is.
    /// Throws what unregisterCallback() documents.
    MPCABI_API void unregisterCallback(ClientCore* core, const FunctionBytes& callback);

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
