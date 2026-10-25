// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Server, which serves a FunctionCollection on an endpoint, and currentConnection().

#pragma once

#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/server_state.hpp>
#include <mpcabi/rpc/function_collection.hpp>
#include <mpcabi/rpc/options.hpp>
#include <utility>

namespace mpcabi::rpc
{
    MPCABI_BEGIN_NAMESPACE

    /// Serves a copy of a FunctionCollection on an endpoint until it stops. Each client thread that calls gets a
    /// server thread of its own, so the thread_local state of a server function belongs to one client thread. A call
    /// whose name or signature fingerprint matches no bound function is refused before it runs.
    /// \par Thread safety
    /// run(), requestStop() and stats() are thread-safe.
    /// \par Lifetime
    /// A server function may destroy its Server: the threads end once their calls returned, and the calls in progress
    /// keep what they use alive.
    /// \par Trust
    /// Arguments arrive as the client wrote them; mpcabi checks only its own metadata ("SECURITY.md, Trust model").
    /// \snippet test_rpc_snippets.cpp server
    class Server final
    {
      public:
        /// Starts serving a copy of `functions` on `endpoint`; clients can connect once it returns. It first binds the
        /// stub sets of `options` and of the IpcTypeTraits init hooks of `functions` (CallbackStubSet); when the start
        /// then fails, a type that no other Server binds returns unbound.
        /// \param endpoint 1 to MPCABI_MAX_OBJECT_NAME_BYTES - 1 characters from [A-Za-z0-9._-]
        /// \param functions copied
        /// \param options copied
        /// \throws RpcError (InvalidName) for an invalid endpoint
        /// \throws RpcError (InvalidArgument) for an option out of range; the message names the field
        /// \throws CallbackError (InvalidArgument) when a stub set gives a callback type another wire name or
        /// CopyCString list than an earlier set of the process, or its name belongs to another type; the message names
        /// both
        /// \throws CallbackError (Exhausted) beyond MPCABI_MAX_CALLBACK_TYPE_COUNT callback types bound in the process
        /// \throws RpcError (OsError) when a live server uses the endpoint or an object cannot be created
        /// \throws RpcError (Exhausted) when memory runs out or the accept thread cannot start
        Server(const char* const endpoint, const FunctionCollection& functions, const ServerOptions& options = {})
            : Server{detail::startRpcServer(endpoint, functions, options)}
        {
        }

        /// requestStop(), then waits as run() does; on one of the server's own threads it does not wait. Never destroy
        /// a Server from DllMain or from a static destructor of a DLL.
        ~Server()
        {
            detail::releaseServer(std::move(core_));
        }

        Server(const Server&) = delete;
        Server& operator=(const Server&) = delete;
        Server(Server&&) = delete;
        Server& operator=(Server&&) = delete;

        /// Waits until the server stopped (requestStop()) and its threads ended. Later and concurrent callers wait for
        /// the first.
        /// \throws RpcError (RuntimeError) on one of the server's own threads
        /// \throws RpcError with the failure of the accept thread, to the first caller
        /// \par Blocking
        /// Until every connection closed after requestStop(), without timeout: a server function that never returns
        /// keeps its connection open. One that waits here or in ~Server on a thread of the program, nested in that
        /// thread's call of a client's callback, never returns. On Windows, in a thread_local destructor it waits
        /// forever when a client connects or makes its first call meanwhile.
        void run()
        {
            detail::joinServer(*core_);
        }

        /// Asks the server to stop and returns at once: it accepts no new connection, calls in progress finish and get
        /// their replies, a later call fails with TransportError (Closed), and each connection closes. Callable from a
        /// server function.
        void requestStop() noexcept
        {
            detail::requestServerStop(*core_);
        }

        /// The counters of the server.
        [[nodiscard]] ServerStats stats() const noexcept
        {
            return detail::serverStats(*core_, *state_);
        }

      private:
        explicit Server(detail::StartedServer&& started) noexcept
            : core_{std::move(started.core)}, state_{std::move(started.state)}
        {
        }

        std::shared_ptr<detail::ServerCore> core_;
        std::shared_ptr<detail::ServerState> state_;
    };

    /// The connection whose call the calling thread serves: that of the innermost server function running on it.
    /// \return NoConnection outside a server function
    [[nodiscard]] inline ConnectionId currentConnection() noexcept
    {
        return detail::currentConnectionId();
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc
