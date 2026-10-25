// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Options of connect() and Server, the counters they report, connection ids, and the callback pointers that a
/// closed connection released.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mpcabi/config.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/rpc/callback.hpp>
#include <mpcabi/rpc/detail/call_context.hpp>
#include <mpcabi/rpc/detail/function_traits.hpp>
#include <mpcabi/rpc/detail/stubs.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/rpc/traits.hpp>

namespace mpcabi::rpc
{
    MPCABI_BEGIN_NAMESPACE

    /// Id of a connection of a Server: never NoConnection, never reused while the Server lives.
    using ConnectionId = std::uint32_t;

    /// The id of no connection, which currentConnection() returns outside a server function.
    constexpr ConnectionId NoConnection = 0U;

    /// A callback pointer that its client unregistered (ServerOptions::onCallbackReleased), or that a connection held
    /// when it closed (ServerOptions::onDisconnect). Forget every copy of it: a later registration may get the same
    /// pointer.
    class ReleasedCallback final
    {
      public:
        /// The wire name of its callback type, kept for the life of the process.
        const char* wireName() const noexcept
        {
            return wireName_;
        }

        /// Whether `stored`, a pointer of the callback type `T`, is this pointer.
        template <typename T>
        bool is(const T stored) const noexcept
        {
            static_assert(detail::IsFunctionPointer<T>, "a callback is a function pointer");
            return (typeKey_ == &detail::TypeKey<T>::object) && (detail::encodeFunction(stored) == function_);
        }

      private:
        friend struct detail::CallbackAccess;

        ReleasedCallback(const void* const typeKey, const char* const wireName,
                         const detail::FunctionBytes& function) noexcept
            : typeKey_{typeKey}, wireName_{wireName}, function_{function}
        {
        }

        const void* typeKey_;
        const char* wireName_;
        detail::FunctionBytes function_;
    };

    /// Options of the threads that the library starts for a Client or a Server.
    struct ThreadOptions final
    {
        /// Stack size in bytes; 0 keeps the platform default. POSIX raises a smaller value to PTHREAD_STACK_MIN and
        /// rounds it up to whole pages; Windows refuses a value above 4294967295 (UINT_MAX) with RpcError
        /// (InvalidArgument) when it starts a thread.
        std::size_t stackBytes = 0U;

        /// Runs on each new thread, with `user`, before the library uses the thread; null runs nothing. It may run on
        /// several threads at once.
        void (*onStart)(void* user) noexcept = nullptr;

        /// Runs with `user` on each of those threads once the library is done with it; null runs nothing.
        void (*onExit)(void* user) noexcept = nullptr;

        /// Argument of onStart and onExit.
        void* user = nullptr;
    };

    /// Options of connect(), fixed for the life of the Client. Set the fields after default construction.
    struct ConnectOptions final
    {
        /// Bound of connect(), from waiting for the server's listener to its answer, and of setting up the link that
        /// the first call of a thread requests. At most 1 h; 0 or less fails at once. Default 10 s.
        std::chrono::milliseconds handshakeTimeout{DefaultHandshakeTimeoutMs};

        /// Linux: how often the client checks that the server process lives; 1 ms..1 h. Default 1 s.
        std::chrono::milliseconds livenessPeriod{1000};

        /// Windows namespace of the server's objects, and the security descriptor of the objects the client creates
        /// (copied). posixMode is not used.
        os::ObjectAccess access{};

        /// Options of the client's threads.
        ThreadOptions threadOptions{};
    };

    /// Options of a Server, fixed for its life. Set the fields after default construction.
    struct ServerOptions final
    {
        /// Bytes of each argument and result stack of a call, rounded up to a multiple of 64; 1..MaxStackBytes
        /// (MPCABI_MAX_STACK_BYTES). Clients take the server's value. Default 64 KiB.
        std::size_t stackBytes = DefaultStackBytes;

        /// The stubs of the callback types that clients may register, with those that the IpcTypeTraits init hooks
        /// of the FunctionCollection add (TypeRegistration::add()). Default none.
        CallbackStubs callbackStubs{};

        /// Options of the server's threads: the accept thread, one watcher per connection and one thread per calling
        /// client thread.
        ThreadOptions threadOptions{};

        /// Bound of each setup step the server waits for: a client attaching after connect, and the other end
        /// attaching to a link the server set up. At most 1 h; 0 or less fails at once. Default 10 s.
        std::chrono::milliseconds handshakeTimeout{DefaultHandshakeTimeoutMs};

        /// Linux: how often the server checks that each client process lives; also how often the accept thread
        /// wakes while a connect is in progress, on every platform. 1 ms..1 h. Default 1 s.
        std::chrono::milliseconds livenessPeriod{1000};

        /// Links of one connection in each direction, one per thread, counted until the other side ended its thread:
        /// 1..65535. Default 256. One link more fails the first call of a client thread with RpcError (Exhausted),
        /// and makes a server thread's callback return the CallbackPolicy value with that error.
        std::uint32_t maxLinksPerConnection = 256U;

        /// Threads that serve client threads, for the whole server; at least 1. Default 4096. The first call of a
        /// client thread beyond it fails with RpcError (Exhausted).
        std::uint32_t maxResponderThreads = 4096U;

        /// Windows namespace and security descriptor (copied), and POSIX mode, of every object the server creates.
        os::ObjectAccess access{};

        /// Runs with the id of each connection once its client connected; the connection's calls wait until it
        /// returns. It runs on the connection's watcher thread, where a call fails with RpcError, and may run for
        /// several connections at once. What it throws is dropped. Empty runs nothing.
        std::function<void(ConnectionId connection)> onConnect;

        /// Runs once per connection that onConnect saw, after the connection closed (the client closed or died, or
        /// the server stopped) and its last call returned. `released` points to the `count` callback pointers the
        /// connection held, null when there are none; no registration gets one of them before the hook returns. The
        /// rules of onConnect apply.
        std::function<void(ConnectionId connection, const ReleasedCallback* released, std::size_t count)> onDisconnect;

        /// Runs once per callback that a client unregistered (Client::unregisterCallback(), CallbackGuard), with the
        /// pointer it released, unless the connection closed first: onDisconnect then reports it. No registration gets
        /// the pointer before the hook returns. The rules of onConnect apply; while it runs, the client's later
        /// unregistrations wait once the connection's release queue is full.
        std::function<void(ConnectionId connection, const ReleasedCallback& released)> onCallbackReleased;
    };

    /// Counters of a Client (Client::stats()).
    struct ClientStats final
    {
        /// Links of the client's threads that are not closed: one per thread that called and did not release it.
        std::uint32_t callLinks = 0U;

        /// Links that server threads opened to call this client back, not closed.
        std::uint32_t callbackLinks = 0U;

        /// Callbacks registered with the server (Client::registerCallback()).
        std::uint32_t registrations = 0U;

        /// Function pointers of Client::get() bound to this client.
        std::uint32_t boundTrampolines = 0U;

        /// Bytes of each stack of a call, as the server set them (ServerOptions::stackBytes).
        std::size_t stackBytes = 0U;
    };

    /// Counters of a Server (Server::stats()). A server thread counts a connect or link outcome after it answered the
    /// client, so the counter may lag behind what the client sees.
    struct ServerStats final
    {
        /// Connections whose watcher thread has not finished.
        std::uint32_t connections = 0U;

        /// Threads that serve client threads and have not ended.
        std::uint32_t responderThreads = 0U;

        /// Links of client threads whose serving thread has not ended.
        std::uint32_t callLinks = 0U;

        /// Links of server threads that call clients back, not closed.
        std::uint32_t callbackLinks = 0U;

        /// Callback stubs bound to registrations of the server's connections. The server frees a stub that its client
        /// unregistered after onCallbackReleased, and those of a closed connection after its onDisconnect.
        std::uint32_t stubEntries = 0U;

        /// Connections accepted since the server started.
        std::uint64_t acceptedConnections = 0U;

        /// Connect requests refused since the server started, for example during its stop.
        std::uint64_t rejectedConnections = 0U;

        /// Links refused to the first calls of client threads since the server started, for example beyond
        /// maxResponderThreads or while the connection closes.
        std::uint64_t rejectedLinks = 0U;

        /// Links closed because the client broke the protocol on them, since the server started.
        std::uint64_t brokenLinks = 0U;

        /// Calls answered with a failure since the server started: the function threw, no function has the name or
        /// the signature, or the call nested too deep. Calls refused during a stop do not count.
        std::uint64_t failedDispatches = 0U;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc
