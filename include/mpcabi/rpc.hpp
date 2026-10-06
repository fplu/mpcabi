// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Public RPC umbrella API.

#pragma once

#include <mpcabi/rpc/callback.hpp>
#include <mpcabi/rpc/channel.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/function_collection.hpp>
#include <mpcabi/rpc/function_traits.hpp>
#include <mpcabi/rpc/ids.hpp>
#include <mpcabi/rpc/listener.hpp>
#include <mpcabi/rpc/manual_call.hpp>
#include <mpcabi/rpc/remote.hpp>
#include <mpcabi/rpc/runtime.hpp>
#include <mpcabi/rpc/stack.hpp>
#include <mpcabi/rpc/traits.hpp>

namespace mpcabi
{

    /// Runtime-configured RPC facade.
    class Rpc final
    {
      public:
        /// Function collection type used by a server.
        using FunctionCollection = mpcabi::FunctionCollection;

        /// Server type.
        using Server = mpcabi::Server;

        /// Remote connection type.
        using Remote = mpcabi::Remote;

        /// Connects a client remote to an endpoint.
        template <typename... TTypes>
        static Remote connect(const char* const endpoint, UseTypes<TTypes...> types,
                              const HandshakeTimeout handshakeTimeout = HandshakeTimeout{})
        {
            return Remote{endpoint, types, handshakeTimeout};
        }
    };

} // namespace mpcabi
