// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// The connection control block: its layout, its creation by the accept thread and its validated opening by the client.

#pragma once

#include <array>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/names.hpp>
#include <mpcabi/rpc/detail/settings.hpp>
#include <mpcabi/rpc/detail/shared_layout.hpp>
#include <mpcabi/thread/wait_word.hpp>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Sizes and offsets of a control block and of the links of its connection. They follow from the stack size and
    /// the link limit; the client computes them again from those two values and requires every stored one to match.
    struct ControlBlockLayout final
    {
        std::uint32_t stackBytes;
        std::uint32_t mailboxBytes;
        std::uint64_t linkBytes;
        std::uint32_t maxLinksPerDirection;
        std::uint32_t releaseCapacity;
        std::array<std::uint32_t, 2> requestsOffset;
        std::uint32_t releaseOffset;
        std::uint64_t totalBytes;

        /// Layout for links whose stacks have `stackBytes` (a multiple of 64 in 64..MaxStackBytes) and for
        /// `maxLinksPerDirection` (1..65535) links in each direction.
        MPCABI_API static ControlBlockLayout compute(std::uint32_t stackBytes,
                                                     std::uint32_t maxLinksPerDirection) noexcept;

        /// Layout of a server with validated `settings`: its stack size rounded up to a multiple of 64.
        MPCABI_API static ControlBlockLayout compute(const ServerSettings& settings) noexcept;
    };

    /// Rings a control-block doorbell: adds DoorbellRing, which leaves the close bit alone, then wakes the watcher.
    /// Returns false when the wake failed and the handle broke.
    MPCABI_API bool ringDoorbell(thread::SharedWaitWordRef& doorbell) noexcept;

    /// Sets the close bit of a control-block doorbell, then wakes the watcher. Returns false when the wake failed.
    MPCABI_API bool closeDoorbell(thread::SharedWaitWordRef& doorbell) noexcept;

    /// A mapped control block with its three wait words: serverDoorbell (role 0), clientDoorbell (role 1) and
    /// releaseSpace (role 2), all WakeMode::SingleSleeper. On Linux the mapping keeps its descriptor for the liveness
    /// tokens. Not thread-safe as an object; the shared words follow the protocol of docs/internals/synchronization.md.
    class ControlBlock final
    {
      public:
        /// Server side: creates "<endpoint>.<nonce>.k<connectionId>" with `layout`, preallocated, with `access`.
        /// Initializes every field and word (attach Pending, request slots Free, doorbells and release indices 0),
        /// constructs the Creator handles of the three words, calls TestHooks::controlBlockCreated, then publishes
        /// magic. Throws RpcError OsError when the object or a wait word cannot be created.
        MPCABI_API static ControlBlock create(const char* endpoint, std::uint64_t nonce, std::uint32_t connectionId,
                                              const ControlBlockLayout& layout, const ProcessRecord& server,
                                              const mpcabi::os::ObjectAccess& access);

        /// Client side: opens the control block of connection `connectionId` of the server instance `nonce` and
        /// validates a copy of its header in this order: published magic, kind, protocol version, connection id and
        /// nonce; each wire value; the ABI marker; the stack size against MPCABI_MAX_STACK_BYTES; the link limit and
        /// release capacity; the layout. A mismatch raises TransportError ProtocolMismatch that names the option or
        /// field with the server's and the client's values. Throws RpcError OsError when the object or a wait word
        /// cannot be opened.
        ///
        /// On a failure after the object is mapped, it first marks the attach Abandoned and rings the server
        /// doorbell, so the server's watcher closes the connection at once instead of at its attach deadline.
        MPCABI_API static ControlBlock open(const char* endpoint, std::uint64_t nonce, std::uint32_t connectionId,
                                            const mpcabi::os::ObjectAccess& access);

        ControlBlock(ControlBlock&& other) noexcept = default;
        ControlBlock& operator=(ControlBlock&& other) noexcept = default;
        ControlBlock(const ControlBlock&) = delete;
        ControlBlock& operator=(const ControlBlock&) = delete;
        ~ControlBlock() = default;

        MPCABI_API ControlBlockHeader& header() noexcept;

        /// Link-request slot `index` (< layout().maxLinksPerDirection) of the call (client-initiated) or callback
        /// (server-initiated) array.
        MPCABI_API LinkRequestSlot& requestSlot(LinkKind kind, std::uint32_t index) noexcept;

        /// Release-ring entry `index` (< ReleaseCapacity).
        MPCABI_API ReleaseEntry& releaseEntry(std::uint32_t index) noexcept;

        /// The layout this side created or validated.
        MPCABI_API const ControlBlockLayout& layout() const noexcept;

        MPCABI_API std::uint64_t nonce() const noexcept;
        MPCABI_API std::uint32_t connectionId() const noexcept;
        MPCABI_API const ObjectName& name() const noexcept;

        /// The endpoint of the server; the names of the connection's links derive from it.
        const ObjectName& endpoint() const noexcept;

        MPCABI_API mpcabi::os::SharedMemory& memory() noexcept;
        MPCABI_API thread::SharedWaitWordRef& serverDoorbell() noexcept;
        MPCABI_API thread::SharedWaitWordRef& clientDoorbell() noexcept;
        MPCABI_API thread::SharedWaitWordRef& releaseSpace() noexcept;

      private:
        ControlBlock(mpcabi::os::SharedMemory&& memory, const ControlBlockLayout& layout, std::uint64_t nonce,
                     std::uint32_t connectionId, const ObjectName& name, const ObjectName& endpoint,
                     thread::SharedWaitWordRef&& serverDoorbell, thread::SharedWaitWordRef&& clientDoorbell,
                     thread::SharedWaitWordRef&& releaseSpace) noexcept;

        // The mapping is declared first, so the word handles go before it.
        mpcabi::os::SharedMemory memory_;
        ControlBlockLayout layout_;
        std::uint64_t nonce_;
        std::uint32_t connectionId_;
        ObjectName name_;
        ObjectName endpoint_;
        thread::SharedWaitWordRef serverDoorbell_;
        thread::SharedWaitWordRef clientDoorbell_;
        thread::SharedWaitWordRef releaseSpace_;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
