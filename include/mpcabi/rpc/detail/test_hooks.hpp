// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Points where tests inject faults and delays into the transport. Each hook is a process-global atomic function
/// pointer, null unless a test sets it; the transport loads it once at its point and calls it when it is set.

#pragma once

#include <atomic>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/detail/library_thread.hpp>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    struct MessageHeader;

    /// The hooks; none may throw.
    struct TestHooks final
    {
        /// Accept thread, after a control block is initialized and its wait words exist, before its magic is
        /// published: a test changes fields here.
        using ControlBlockCreated = void (*)(mpcabi::os::SharedMemory& controlBlock) noexcept;

        /// Accept thread, after the connection's watcher started and before Accepted is published.
        using BeforeAcceptPublished = void (*)(std::uint32_t connectionId) noexcept;

        /// Creator of a link, after the link is initialized and its wait words exist, before its magic is published.
        using LinkCreated = void (*)(mpcabi::os::SharedMemory& link) noexcept;

        /// Watcher, before it starts a responder thread of `role`; false refuses the start like a failed thread
        /// creation.
        using BeforeResponderStart = bool (*)(LibraryRole role) noexcept;

        /// Server start, between the listener's creation and taking its owner token: a test stalls a creator here.
        using AfterListenerCreated = void (*)(const char* endpoint) noexcept;

        /// Server start, after an existing listener was opened and checked and before its owner token is taken: a test
        /// lets the owner tear down here.
        using BeforeListenerTakeover = void (*)(const char* endpoint) noexcept;

        /// Client thread creating its call link, after the server answered Done and before the thread opens the link:
        /// a test lets the server end the link here.
        using BeforeCallLinkOpened = void (*)() noexcept;

        /// Sender of a message, after it wrote the header and the regions and before it sets FULL: a test changes
        /// the header here, as a broken peer would.
        using MessageWritten = void (*)(MessageHeader& header) noexcept;

        MPCABI_API static std::atomic<ControlBlockCreated> controlBlockCreated;
        MPCABI_API static std::atomic<BeforeAcceptPublished> beforeAcceptPublished;
        MPCABI_API static std::atomic<LinkCreated> linkCreated;
        MPCABI_API static std::atomic<BeforeResponderStart> beforeResponderStart;
        MPCABI_API static std::atomic<AfterListenerCreated> afterListenerCreated;
        MPCABI_API static std::atomic<BeforeListenerTakeover> beforeListenerTakeover;
        MPCABI_API static std::atomic<BeforeCallLinkOpened> beforeCallLinkOpened;
        MPCABI_API static std::atomic<MessageWritten> messageWritten;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
