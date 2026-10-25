// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// The compiled side of rpc::Server: what starts it on the transport.

#pragma once

#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/function_collection.hpp>
#include <mpcabi/rpc/options.hpp>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// The handler of a Server: its copy of the collection, the stub tables it bound, its hooks and counters.
    class ServerState;

    /// What startRpcServer() returns.
    struct StartedServer final
    {
        std::shared_ptr<ServerCore> core;
        std::shared_ptr<ServerState> state;
    };

    /// Server's constructor: copies `functions`, binds the stub sets of `options` and of the collection's
    /// TypeRegistration, then starts the transport server on `endpoint` with `options`, whose handler dispatches on
    /// the copy. Throws what the constructor documents.
    MPCABI_API StartedServer startRpcServer(const char* endpoint, const FunctionCollection& functions,
                                            const ServerOptions& options);

    /// What Server::stats() returns.
    MPCABI_API rpc::ServerStats serverStats(const ServerCore& core, const ServerState& state) noexcept;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
