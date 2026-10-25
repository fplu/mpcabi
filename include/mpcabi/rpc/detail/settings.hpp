// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Server and connection settings as the transport takes them, their validation, and the statistics it reports.
/// ServerOptions and ConnectOptions map onto these structs; validation messages name their fields.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/rpc/options.hpp>
#include <string>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Rounds a stack size up to a multiple of 64, the granularity of every offset in the shared layouts.
    /// `bytes` is at most MaxStackBytes.
    constexpr std::size_t roundStackBytes(const std::size_t bytes) noexcept
    {
        return (bytes + 63U) & ~std::size_t{63U};
    }

    constexpr std::size_t DefaultLinkStackBytes = DefaultStackBytes;

    /// Settings of a server, fixed when it starts.
    struct ServerSettings final
    {
        /// Stack size of every link of the server, rounded up to a multiple of 64 (roundStackBytes); 1..MaxStackBytes.
        std::size_t stackBytes = DefaultLinkStackBytes;

        /// Linux: how often a watcher probes its peer. Also the accept thread's probe period while a connect slot is
        /// held. 1 ms..1 h.
        std::chrono::milliseconds livenessPeriod{1000};

        /// Bound of each setup step: connect attach, link creation. At most 1 h; 0 or less fails at once.
        std::chrono::milliseconds handshakeTimeout{DefaultHandshakeTimeoutMs};

        /// Links per connection and direction; 1..65535.
        std::uint32_t maxLinksPerConnection = 256U;

        /// Responder threads of the whole server; at least 1.
        std::uint32_t maxResponderThreads = 4096U;

        /// Namespace, Windows security descriptor and POSIX mode of every object the server creates.
        mpcabi::os::ObjectAccess access{};

        /// Options of the server's threads.
        ThreadOptions threadOptions{};
    };

    /// Settings of a client connection, fixed when it connects.
    struct ConnectSettings final
    {
        /// Bound of each setup step: waiting for the listener, connect, link creation. At most 1 h; 0 or less fails
        /// at once.
        std::chrono::milliseconds handshakeTimeout{DefaultHandshakeTimeoutMs};

        /// Linux: how often the client watcher probes the server. 1 ms..1 h.
        std::chrono::milliseconds livenessPeriod{1000};

        /// Namespace of the server's objects, and the Windows security descriptor of the liveness mutexes the client
        /// creates.
        mpcabi::os::ObjectAccess access{};

        /// Options of the client's threads.
        ThreadOptions threadOptions{};
    };

    /// Counters of a server.
    struct ServerStats final
    {
        std::uint32_t connections = 0U;

        /// Call links whose server thread was not reaped yet.
        std::uint32_t callLinks = 0U;

        /// Callback links of the server's threads that are not closed.
        std::uint32_t callbackLinks = 0U;

        /// Server threads of call links (S_T) not reaped yet.
        std::uint32_t responderThreads = 0U;

        /// Highest responderThreads value since the server started.
        std::uint32_t peakResponderThreads = 0U;

        // Since the server started: connect requests accepted and rejected, call-link requests that the watchers
        // rejected, links of the server closed for a protocol violation (Link::violation()), and Failure replies other
        // than Stopping to requests of its connections.
        std::uint64_t acceptedConnections = 0U;
        std::uint64_t rejectedConnections = 0U;
        std::uint64_t rejectedLinks = 0U;
        std::uint64_t brokenLinks = 0U;
        std::uint64_t failedDispatches = 0U;
    };

    /// Counters of a client connection.
    struct ClientStats final
    {
        /// Call and callback links of the connection that are not closed.
        std::uint32_t links = 0U;

        /// The callback links among `links`.
        std::uint32_t callbackLinks = 0U;

        /// Callback threads (D_E) not joined yet.
        std::uint32_t responderThreads = 0U;

        /// The watcher M and the callback threads, not joined yet.
        std::uint32_t libraryThreads = 0U;
    };

    /// Throws RpcError InvalidArgument with `message`, which names the setting.
    [[noreturn]] inline void failInvalidSetting(const std::string& message)
    {
        fail<RpcError>(mpcabi::detail::LastErrorCode::InvalidArgument, message);
    }

    /// Throws RpcError InvalidArgument naming `field` unless 1 <= `bytes` <= MaxStackBytes and
    /// roundStackBytes(`bytes`) <= MaxStackBytes.
    inline void validateStackBytes(const std::size_t bytes, const char* const field)
    {
        if ((bytes == 0U) || (bytes > MaxStackBytes) || (roundStackBytes(bytes) > MaxStackBytes))
        {
            failInvalidSetting(std::string{field} + " is " + std::to_string(bytes) + "; it must be in 1.." +
                               std::to_string(MaxStackBytes) +
                               " after rounding up to a multiple of 64 (MPCABI_MAX_STACK_BYTES)");
        }
    }

    /// Throws RpcError InvalidArgument naming `field` unless 1 ms <= `period` <= 1 h.
    inline void validateLivenessPeriod(const std::chrono::milliseconds period, const char* const field)
    {
        if ((period < std::chrono::milliseconds{1}) || (period > std::chrono::hours{1}))
        {
            failInvalidSetting(std::string{field} + " is " + std::to_string(period.count()) +
                               " ms; it must be between 1 ms and 1 h");
        }
    }

    /// Throws RpcError InvalidArgument naming `field` when `timeout` exceeds 1 h.
    inline void validateHandshakeTimeout(const std::chrono::milliseconds timeout, const char* const field)
    {
        if (timeout > std::chrono::hours{1})
        {
            failInvalidSetting(std::string{field} + " is " + std::to_string(timeout.count()) +
                               " ms; it must be at most 1 h");
        }
    }

    /// Throws RpcError InvalidArgument naming the first field of `settings` out of range.
    inline void validateServerSettings(const ServerSettings& settings)
    {
        validateStackBytes(settings.stackBytes, "ServerOptions::stackBytes");
        validateLivenessPeriod(settings.livenessPeriod, "ServerOptions::livenessPeriod");
        validateHandshakeTimeout(settings.handshakeTimeout, "ServerOptions::handshakeTimeout");
        if ((settings.maxLinksPerConnection == 0U) || (settings.maxLinksPerConnection > 65535U))
        {
            failInvalidSetting("ServerOptions::maxLinksPerConnection is " +
                               std::to_string(settings.maxLinksPerConnection) + "; it must be in 1..65535");
        }
        if (settings.maxResponderThreads == 0U)
        {
            failInvalidSetting("ServerOptions::maxResponderThreads is 0; it must be at least 1");
        }
    }

    /// Throws RpcError InvalidArgument naming the first field of `settings` out of range.
    inline void validateConnectSettings(const ConnectSettings& settings)
    {
        validateHandshakeTimeout(settings.handshakeTimeout, "ConnectOptions::handshakeTimeout");
        validateLivenessPeriod(settings.livenessPeriod, "ConnectOptions::livenessPeriod");
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
