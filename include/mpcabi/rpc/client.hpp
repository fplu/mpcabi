// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Client, a connection to a Server, and connect(), which makes one.

#pragma once

#include <chrono>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc/callback.hpp>
#include <mpcabi/rpc/detail/call_context.hpp>
#include <mpcabi/rpc/detail/client_core.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/fingerprint.hpp>
#include <mpcabi/rpc/detail/function_traits.hpp>
#include <mpcabi/rpc/detail/trampolines.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/function_collection.hpp>
#include <mpcabi/rpc/options.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <type_traits>
#include <utility>

namespace mpcabi::rpc
{
    MPCABI_BEGIN_NAMESPACE

    class Client;

    template <typename TResult>
    class ManualCall;

    template <typename T, typename TEncoder>
    class ManualFunction;

    /// Connects to the Server of `endpoint`: waits for its listener, then sets the connection up.
    /// \param endpoint the server's endpoint: 1 to MPCABI_MAX_OBJECT_NAME_BYTES - 1 characters from [A-Za-z0-9._-]
    /// \param options copied
    /// \return the open Client
    /// \throws RpcError (InvalidName) for an invalid endpoint
    /// \throws RpcError (InvalidArgument) for an option out of range; the message names the field
    /// \throws RpcError (Exhausted) when every connect slot of the listener is busy: retry later
    /// \throws RpcError (OsError) when an object of the connection cannot be opened
    /// \throws TransportError (Timeout) when no listener answered within options.handshakeTimeout
    /// \throws TransportError (ProtocolMismatch) when the server was built with another protocol or limits
    /// \throws TransportError (Closed) when the server stops before it accepted the connection
    /// \par Blocking
    /// At most options.handshakeTimeout in all, for the listener and the server's answer.
    [[nodiscard]] inline Client connect(const char* endpoint, const ConnectOptions& options = {});

    /// connect() that first runs the IpcTypeTraits init hooks of `TTypes`; the Client keeps the callback types they
    /// declare.
    /// \param endpoint as connect() takes it
    /// \param options copied
    /// \param types the types whose init hooks run
    /// \return the open Client
    /// \throws CallbackError as TypeRegistration::registerCallbackType() does, and what connect() throws
    template <typename... TTypes>
    [[nodiscard]] Client connect(const char* endpoint, const ConnectOptions& options, UseTypes<TTypes...> types);

    /// A connection to a Server, made by connect(). get() gives function pointers that call the server's functions.
    /// Calls from different threads run at once, each on a server thread of its own. Re-entrancy is per connection:
    /// a callback handler that calls the same server through another Client reaches another server thread, which
    /// deadlocks when it needs what the waiting server function holds. Use one Client per server and process.
    ///
    /// An empty Client, default-constructed or moved from, is not open: close() does nothing on it, isOpen() returns
    /// false, and its other members throw TransportError (Closed).
    /// \par Thread safety
    /// Every member function is thread-safe, close() included; assignment and destruction are not.
    /// \par Lifetime
    /// The function pointers of get() hold no reference to the Client.
    /// \snippet test_rpc_snippets.cpp client
    class Client final
    {
      public:
        /// An empty Client.
        Client() noexcept = default;

        /// Calls close().
        ~Client()
        {
            close();
        }

        Client(const Client&) = delete;
        Client& operator=(const Client&) = delete;
        Client(Client&& other) noexcept = default;

        /// Closes this Client, then takes over `other`, which becomes empty.
        Client& operator=(Client&& other) noexcept
        {
            if (this != &other)
            {
                close();
                core_ = std::move(other.core_);
            }
            return *this;
        }

        /// Closes the connection: calls in progress on other threads and the function pointers of get()
        /// fail with TransportError (Closed), and the connection's threads end. Idempotent. Never call it from DllMain
        /// or from a static destructor of a DLL.
        /// \par Blocking
        /// Until the connection's threads ended, never for calls in progress; a second caller waits for the first. On
        /// Windows, in a thread_local destructor it waits forever when the server opens a link to this Client
        /// meanwhile.
        void close() noexcept
        {
            if (core_ != nullptr)
            {
                detail::closeClient(*core_);
            }
        }

        /// Whether calls may start: false for an empty or closed Client, and once the server closed or died.
        bool isOpen() const noexcept
        {
            return (core_ != nullptr) && detail::isClientOpen(*core_);
        }

        /// Closes the calling thread's link to the server, so the server thread paired with it ends; the thread's
        /// next call sets up a new link. Call it while the thread has no call in progress on this Client.
        /// \throws TransportError (Closed) for an empty Client
        void releaseCurrentThread()
        {
            detail::releaseClientThread(core());
        }

        /// The counters of this Client.
        /// \throws TransportError (Closed) for an empty Client
        [[nodiscard]] ClientStats stats() const
        {
            return detail::clientStats(core());
        }

        /// A function pointer that calls the server's function `name` on this connection. The same name gives the
        /// same pointer; any other (connection, name) gets one of its own from the MPCABI_MAX_FUNCTION_COUNT
        /// trampolines of `T` in this module. A call waits for its reply without a time limit (get() with a timeout).
        ///
        /// A call throws RemoteError (Remote) when the function threw, with its text; RpcError (InvalidName) when the
        /// server binds no function `name`; RpcError (ProtocolMismatch) when its signature differs; TransportError
        /// (Closed) once the connection or the server closed; TransportError (Timeout) when the link of a thread's
        /// first call is not set up within ConnectOptions::handshakeTimeout; RpcError (Exhausted) when that link would
        /// exceed ServerOptions::maxLinksPerConnection or maxResponderThreads. When `T` is noexcept, a failed call
        /// records the failure as the last error and, instead of throwing, writes the FailureValue of its
        /// out-parameters and returns CallbackPolicy<T>::onFailure(); a stand-in replaces both (get() with a stand-in).
        /// After close(), the pointer fails with TransportError (Closed) until a get() of any Client takes its
        /// trampoline over; it then calls that binding.
        /// \param name the function's name, shorter than MPCABI_MAX_FUNCTION_NAME_BYTES; copied
        /// \return a pointer to a trampoline of this module, valid while the module stays loaded
        /// \throws RpcError (InvalidName) for a null or too long name
        /// \throws RpcError (InvalidArgument) when this Client binds `name` with type `T` and a stand-in or a timeout
        /// \throws RpcError (Exhausted) when every trampoline of `T` is bound; the message names
        /// MPCABI_MAX_FUNCTION_COUNT
        /// \throws TransportError (Closed) for a closed or empty Client
        template <typename T>
        [[nodiscard]] T get(const char* const name)
        {
            static_assert(detail::IsFunctionPointer<T>, "get<T>() takes a function pointer type");
            return bindFunction<T>(name, detail::FunctionBytes{}, detail::NoTimeout);
        }

        /// get() whose calls wait for the reply until `timeout` passed since the request was sent. A call that waits
        /// longer closes this Client, as close() does, and fails with TransportError (Timeout); the server function
        /// runs on, and the outcome of the call is unknown. A reply that came by then still counts. A callback handler
        /// that runs on the waiting thread is never cut short: the call fails once it returned, and runs no callback
        /// after the timeout. A thread's first call sets up its link before it sends, within
        /// ConnectOptions::handshakeTimeout. Every get() of `name` with type `T` on this Client must give the same
        /// timeout.
        /// \param name as get() takes it
        /// \param timeout 1 ms to 1 h
        /// \return as get() returns
        /// \throws RpcError (InvalidArgument) for a timeout out of range, or when this Client binds `name` with type
        /// `T` and another timeout or none
        /// \throws what get() throws
        /// \par Blocking
        /// A call past its timeout then waits as close() does, also for the callback handlers that run on the
        /// Client's threads: never make it while holding a lock that such a handler takes.
        template <typename T>
        [[nodiscard]] T get(const char* const name, const std::chrono::milliseconds timeout)
        {
            static_assert(detail::IsFunctionPointer<T>, "get<T>() takes a function pointer type");
            return bindFunction<T>(name, detail::FunctionBytes{}, timeout);
        }

        /// get() of a noexcept `T` whose failed calls return `standIn(arguments...)`, after the failure was recorded
        /// as the last error: the stand-in reports it the way the C API of `T` does, through the result, an
        /// out-parameter, errno or otherwise, in place of the FailureValue and CallbackPolicy values. It runs on the
        /// calling thread and gets the caller's arguments by move; buffers that the call copies back are as the caller
        /// left them. Every get() of `name` with type `T` on this Client must give the same stand-in.
        /// \param name as get() takes it
        /// \param standIn a function of type `T`, such as a lambda without captures; null for none
        /// \return as get() returns
        /// \throws RpcError (InvalidArgument) when this Client binds `name` with type `T` and another stand-in or none
        /// \throws what get() throws
        /// \snippet errors.cpp stand-in
        template <typename T>
        [[nodiscard]] T get(const char* const name, const T standIn)
        {
            static_assert(detail::IsFunctionPointer<T>, "get<T>() takes a function pointer type");
            static_assert(detail::FunctionTraits<T>::IsNoexcept,
                          "a stand-in takes over the failed calls of a noexcept function pointer: declare T noexcept");
            return bindFunction<T>(name, detail::encodeFunction<typename detail::FunctionTraits<T>::Canonical>(standIn),
                                   detail::NoTimeout);
        }

        /// get() with a timeout and a stand-in: a call that waits longer than `timeout` closes this Client and returns
        /// `standIn(arguments...)`, with the last error Timeout.
        /// \param name as get() takes it
        /// \param timeout as get() with a timeout takes it
        /// \param standIn as get() with a stand-in takes it
        /// \return as get() returns
        /// \throws what get() with a timeout and get() with a stand-in throw
        template <typename T>
        [[nodiscard]] T get(const char* const name, const std::chrono::milliseconds timeout, const T standIn)
        {
            static_assert(detail::IsFunctionPointer<T>, "get<T>() takes a function pointer type");
            static_assert(detail::FunctionTraits<T>::IsNoexcept,
                          "a stand-in takes over the failed calls of a noexcept function pointer: declare T noexcept");
            return bindFunction<T>(name, detail::encodeFunction<typename detail::FunctionTraits<T>::Canonical>(standIn),
                                   timeout);
        }

        /// A ManualFunction, called as a function of type `T`, that calls the server's function `name` through
        /// `encoder`, which writes the arguments itself: each call runs `encoder(call, parameters...)` with a new
        /// ManualCall `call`, and returns what the encoder returns, normally `call.invoke(...)`. When `T` is noexcept,
        /// a failed call records the failure as the last error and fails as a call through get() does. Defined in
        /// <mpcabi/rpc/manual_call.hpp>.
        /// \param name the function's name, shorter than MPCABI_MAX_FUNCTION_NAME_BYTES; copied
        /// \param encoder copied; called as a const object, on the calling thread
        /// \return the function; see ManualFunction for its thread safety and lifetime
        /// \throws RpcError (InvalidName) for a null or too long name
        /// \throws TransportError (Closed) for a closed or empty Client
        template <typename T, typename TEncoder>
        [[nodiscard]] ManualFunction<T, TEncoder> getManual(const char* name, TEncoder encoder);

        /// getManual() of a noexcept `T` whose failed calls return `standIn(arguments...)`, as with get().
        /// \param name as getManual() takes it
        /// \param encoder as getManual() takes it
        /// \param standIn a function of type `T`; null for none
        /// \return the function
        /// \throws what getManual() throws
        template <typename T, typename TEncoder>
        [[nodiscard]] ManualFunction<T, TEncoder> getManual(const char* name, TEncoder encoder, T standIn);

        /// Registers `handler` with the server as a callback of type `T` and returns the server's stub for it
        /// (CallbackStubSet). A call of the stub runs `handler(call, parameters...)` with a CallbackCall `call`: on the
        /// thread whose call to the server waits, when the server calls the stub while it serves that call; otherwise
        /// on a thread of the Client, one per server thread that calls. The result travels back; when the handler
        /// throws, the stub fails with Remote. Each registration is distinct, also of one handler object, and lasts
        /// until unregisterCallback() or close().
        /// \param name the wire name of `T`, which the server's CallbackStubSet declares, shorter than
        /// MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES; copied. A Client gives each type one name.
        /// \param handler moved or copied; destroyed outside library locks once the registration ended and no call of
        /// it runs
        /// \return the stub, an address in the server process: pass it to server functions that take a `T`, never call
        /// it here
        /// \throws CallbackError (InvalidName) for a null or too long name, or one the server binds no stubs for
        /// \throws CallbackError (ProtocolMismatch) when the server's stubs of `name` have another signature
        /// \throws CallbackError (InvalidArgument) when this Client registered `T` under another name, or `name` with
        /// another type
        /// \throws CallbackError (Exhausted) when every stub of `name` is bound (the message names their count and
        /// MPCABI_MAX_CALLBACK_SLOT_COUNT), or beyond MPCABI_MAX_CALLBACK_OBJECT_COUNT registrations or
        /// MPCABI_MAX_CALLBACK_TYPE_COUNT types of this Client
        /// \throws TransportError (Closed) for a closed or empty Client, and what a call through get() throws
        /// \par Blocking
        /// Until the server answered, without timeout; a thread's first call also sets its link up.
        /// \snippet test_rpc_snippets.cpp callback
        template <typename T, typename THandler>
        [[nodiscard]] T registerCallback(const char* const name, THandler&& handler)
        {
            return detail::decodeFunction<T>(
                registerCallbackPaired<T>(name, nullptr, std::forward<THandler>(handler)).stub);
        }

        /// registerCallback() that pairs `localFunction` with the stub: a call that passes `localFunction` sends the
        /// stub, and resolveCallback() gives the stub for it.
        /// \param name as registerCallback() takes it
        /// \param localFunction a function of this process, paired with no other registration of this Client
        /// \param handler as registerCallback() takes it
        /// \return the stub
        /// \throws CallbackError (InvalidArgument) for a null `localFunction` or one paired already, and what
        /// registerCallback() throws
        template <typename T, typename THandler>
        [[nodiscard]] T registerCallback(const char* const name, const T localFunction, THandler&& handler)
        {
            const detail::FunctionBytes local = pairedBytes(localFunction);
            return detail::decodeFunction<T>(
                registerCallbackPaired<T>(name, &local, std::forward<THandler>(handler)).stub);
        }

        /// registerCallback() whose registration a CallbackGuard ends.
        /// \param name as registerCallback() takes it
        /// \param handler as registerCallback() takes it
        /// \return the guard; its get() gives the stub
        /// \throws what registerCallback() throws
        /// \snippet test_rpc_snippets.cpp guard
        template <typename T, typename THandler>
        CallbackGuard<T> registerCallbackWithGuard(const char* const name, THandler&& handler)
        {
            return guard<T>(registerCallbackPaired<T>(name, nullptr, std::forward<THandler>(handler)));
        }

        /// registerCallback() with a paired local function, whose registration a CallbackGuard ends.
        /// \param name as registerCallback() takes it
        /// \param localFunction as registerCallback() takes it
        /// \param handler as registerCallback() takes it
        /// \return the guard; its get() gives the stub
        /// \throws what registerCallback() with a local function throws
        template <typename T, typename THandler>
        CallbackGuard<T> registerCallbackWithGuard(const char* const name, const T localFunction, THandler&& handler)
        {
            const detail::FunctionBytes local = pairedBytes(localFunction);
            return guard<T>(registerCallbackPaired<T>(name, &local, std::forward<THandler>(handler)));
        }

        /// Ends the registration of `callback`: no call of its handler starts once this returns, and it destroys the
        /// handler outside library locks; inside the handler it returns at once, and the handler is destroyed when that
        /// call returns. A later call of the stub fails with Closed (CallbackStubSet); the server frees the stub after
        /// ServerOptions::onCallbackReleased. Does nothing once the Client is closed, which ended every registration.
        /// \param callback the stub that registerCallback() returned, or the local function paired with it
        /// \throws CallbackError (InvalidArgument) when `callback` is not registered with this open Client
        /// \throws TransportError (Closed) for an empty Client
        /// \par Blocking
        /// Until the calls of the handler on other threads returned, without timeout: never call it while holding a
        /// lock that the handler takes. Also while the connection's release queue is full, until the server takes
        /// entries out (ServerOptions::onCallbackReleased).
        template <typename T>
        void unregisterCallback(const T callback)
        {
            static_assert(detail::IsFunctionPointer<T>, "unregisterCallback() takes a callback pointer");
            detail::unregisterCallback(core_.get(), detail::encodeFunction(callback));
        }

      private:
        template <typename>
        friend class ManualCall;

        friend Client connect(const char* endpoint, const ConnectOptions& options);

        template <typename... TTypes>
        friend Client connect(const char* endpoint, const ConnectOptions& options, UseTypes<TTypes...> types);

        explicit Client(std::shared_ptr<detail::ClientCore> core) noexcept : core_{std::move(core)} {}

        template <typename T>
        T bindFunction(const char* const name, const detail::FunctionBytes& standIn,
                       const std::chrono::milliseconds timeout)
        {
            // The thunks find the pool under this spelling.
            using Canonical = typename detail::FunctionTraits<T>::Canonical;
            return detail::ThunkTable<T>::thunks[detail::bindTrampoline(detail::trampolinePool<Canonical>(),
                                                                        core_.get(), name, standIn, timeout)];
        }

        detail::ClientCore& core() const
        {
            return detail::translateErrors(
                [this]() -> detail::ClientCore&
                {
                    if (core_ == nullptr)
                    {
                        detail::fail<TransportError>(LastErrorCode::Closed,
                                                     "the Client is empty: default-constructed or moved from");
                    }
                    return *core_;
                });
        }

        template <typename T, typename THandler>
        detail::Registration registerCallbackPaired(const char* const name, const detail::FunctionBytes* const local,
                                                    THandler&& handler)
        {
            static_assert(detail::IsFunctionPointer<T>, "registerCallback<T>() takes a function pointer type");
            static_assert(detail::IsHandler<std::decay_t<THandler>, T>,
                          "a callback handler is called as handler(CallbackCall&, parameters of T...)");
            try
            {
                return detail::registerCallback(core_.get(), name, &detail::TypeKey<T>::object,
                                                detail::fingerprint<T>(), local,
                                                detail::makeHandler<T>(std::forward<THandler>(handler)));
            }
            catch (...)
            {
                detail::rethrowAsRpcError();
            }
        }

        template <typename T>
        static detail::FunctionBytes pairedBytes(const T localFunction)
        {
            static_assert(detail::IsFunctionPointer<T>, "registerCallback<T>() takes a function pointer type");
            return detail::translateErrors(
                [localFunction]
                {
                    if (localFunction == nullptr)
                    {
                        detail::fail<CallbackError>(LastErrorCode::InvalidArgument,
                                                    "the local function to pair with the callback is null");
                    }
                    return detail::encodeFunction(localFunction);
                });
        }

        template <typename T>
        CallbackGuard<T> guard(const detail::Registration& registration) const noexcept
        {
            return CallbackGuard<T>{core_, registration.objectId, detail::decodeFunction<T>(registration.stub)};
        }

        std::shared_ptr<detail::ClientCore> core_;
    };

    inline Client connect(const char* const endpoint, const ConnectOptions& options)
    {
        return Client{detail::connectClient(endpoint, options, TypeRegistration{})};
    }

    template <typename... TTypes>
    Client connect(const char* const endpoint, const ConnectOptions& options, const UseTypes<TTypes...> types)
    {
        TypeRegistration registration;
        detail::initializeTypes(registration, types);
        return Client{detail::connectClient(endpoint, options, registration)};
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc
