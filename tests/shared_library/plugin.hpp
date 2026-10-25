// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The plugin of the shared-library tests: mpcabi code compiled into a shared library of its own, which the
// test executable calls with its Clients.

#pragma once

#include <cstdint>
#include <mpcabi/rpc.hpp>

#if defined(_WIN32)
#if defined(MPCABI_PLUGIN_BUILDING)
#define MPCABI_PLUGIN_API __declspec(dllexport)
#else
#define MPCABI_PLUGIN_API __declspec(dllimport)
#endif
#else
#define MPCABI_PLUGIN_API __attribute__((visibility("default")))
#endif

namespace mpcabi::test::plugin
{
    /// The callback that the peer's "outer" function calls back while it serves the call.
    using Nested = void (*)();

    /// The callback type whose stubs the plugin declares (callbackStubs()).
    using Callback = int (*)(int value);

    /// Registers with `client` the callback "plugin.Nested", whose handler calls the server's "threadId" through a
    /// trampoline that this library obtained, and stores its result in `*serverThread`.
    /// \return the stub to pass to the server's "outer"
    MPCABI_PLUGIN_API Nested registerNestedHandler(mpcabi::rpc::Client& client, std::uint64_t* serverThread);

    /// Calls the server's "missing", which it does not bind, through a noexcept trampoline that this library obtained.
    /// \return what the trampoline returned: 0, from the default CallbackPolicy
    MPCABI_PLUGIN_API std::int32_t callMissingFunction(mpcabi::rpc::Client& client);

    /// The stubs of Callback under the name "plugin.Callback", for ServerOptions::callbackStubs.
    MPCABI_PLUGIN_API mpcabi::rpc::CallbackStubs callbackStubs();

    /// Calls `callback`, a stub of callbackStubs(), as a server function of this library would.
    MPCABI_PLUGIN_API int fire(Callback callback, int value);
} // namespace mpcabi::test::plugin

namespace mpcabi::rpc
{
    /// A failed call of a stub of plugin::Callback returns -1.
    template <>
    struct CallbackPolicy<mpcabi::test::plugin::Callback>
    {
        static int onFailure(LastErrorCode /*code*/, const char* /*message*/) noexcept
        {
            return -1;
        }
    };
} // namespace mpcabi::rpc
