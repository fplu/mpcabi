// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from limits.hpp.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace mpcabi
{

    /// Maximum byte count carried by one RPC stack payload.
    static constexpr std::size_t MaxStackBytes = 65536U;

    /// Default runtime-configured stack payload capacity.
    static constexpr std::size_t DefaultStackBytes = 8192U;

    /// Maximum alignment supported by SharedStack typed storage.
    static constexpr std::size_t MaxStackAlignment = 64U;

    /// Maximum byte count used to store a function pointer representation.
    static constexpr std::size_t MaxFunctionPointerBytes = 32U;

    /// Maximum byte count for a registered function name.
    static constexpr std::size_t MaxFunctionNameBytes = 64U;

    /// Maximum byte count for an endpoint or session name.
    static constexpr std::size_t MaxEndpointNameBytes = 128U;

    /// Maximum number of entries in one function collection.
    static constexpr std::size_t MaxFunctionCount = 32U;

    /// Maximum byte count used to store a callback type name on the wire.
    static constexpr std::size_t MaxCallbackTypeNameBytes = 512U;

    /// Maximum number of callback types registered by one endpoint.
    static constexpr std::size_t MaxCallbackTypeCount = 16U;

    /// Maximum number of static callback slots per callback type.
    static constexpr std::size_t MaxCallbackSlotCount = 16U;

    /// Maximum number of locally exported callback objects.
    static constexpr std::size_t MaxCallbackObjectCount = 64U;

    /// Maximum number of active inbound callback slot bindings.
    static constexpr std::size_t MaxCallbackBindingCount = 64U;

    /// Maximum number of pointer copies attached to one callback invocation.
    static constexpr std::size_t MaxCallbackPointerCopyCount = 8U;

    /// Maximum number of nested RPC frames per logical thread.
    static constexpr std::size_t MaxFrameDepth = 32U;

    /// Maximum number of pending messages parked by one runtime.
    static constexpr std::size_t MaxPendingMessageCount = 16U;

    /// Maximum number of messages stored in each shared-memory direction queue.
    static constexpr std::size_t MaxQueueMessageCount = 16U;

    /// Default number of messages stored in each shared-memory direction queue.
    static constexpr std::size_t DefaultQueueMessageCount = 4U;

    /// Default queue capacity selected by Rpc::Server when not overridden.
    static constexpr std::size_t DefaultServerQueueCapacity = 16U;

    /// Maximum number of client connection requests that can be pending in the listener control plane.
    /// This is not a limit on established server sessions; server session workers are stored dynamically.
    static constexpr std::size_t MaxPendingConnectionCount = 64U;

    /// Wire protocol version expected by both peers.
    static constexpr std::uint32_t ProtocolVersion = 4U;

    /// ABI marker used during channel validation.
    static constexpr std::uint32_t AbiMarker = 0x01020304U;

    /// Default timeout used only during listener/session initialization handshakes.
    static constexpr std::uint32_t DefaultHandshakeTimeoutMs = 10000U;

    /// Backward-compatible spelling for the default handshake timeout.
    static constexpr std::uint32_t DefaultOperationTimeoutMs = DefaultHandshakeTimeoutMs;

    /// Strong type naming the bounded wait budget for listener/session setup.
    ///
    /// This timeout applies only to rendezvous and initialization. Established RPC traffic uses blocking channel
    /// operations because user code, nested callbacks, and queue backpressure may block indefinitely.
    class HandshakeTimeout final
    {
      public:
        /// Creates a handshake timeout value. Zero means fail fast; negative values are treated as already expired.
        explicit constexpr HandshakeTimeout(
            const std::chrono::milliseconds value = std::chrono::milliseconds{DefaultHandshakeTimeoutMs}) noexcept
            : value_{value}
        {
        }

        /// Returns the handshake timeout duration.
        constexpr std::chrono::milliseconds value() const noexcept
        {
            return value_;
        }

      private:
        /// Timeout duration.
        std::chrono::milliseconds value_;
    };

    /// Wire protocol marker used to identify initialized shared memory.
    static constexpr std::uint32_t ChannelMagic = 0x4D504343U;

    /// Wire protocol marker used to identify initialized listener shared memory.
    static constexpr std::uint32_t ListenerMagic = 0x4D504C53U;

} // namespace mpcabi
