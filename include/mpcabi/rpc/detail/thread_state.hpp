// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Per-thread state of the transport: dispatch stack, link registry, stack cache and library-thread record. Compiled
/// accessors reach it; no header declares a thread_local.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/library_thread.hpp>
#include <mpcabi/rpc/detail/stack.hpp>
#include <vector>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// End of a link: the initiator sends requests on it, the responder answers them.
    enum class LinkSide : std::uint8_t
    {
        Initiator = 0U,
        Responder = 1U
    };

    /// One request being dispatched on this thread; the dispatch stack keeps the innermost last.
    struct DispatchEntry final
    {
        std::uint64_t connectionSerial;
        Connection* connection;     // kept alive by the responder record or the in-flight call that dispatches
        std::shared_ptr<Link> link; // pins the link while the request is dispatched
        LinkSide side;              // this thread's end of `link`
        std::uint32_t depth;        // depth of the request being dispatched
        void* context;              // connection context (ConnectionInfo::context)
        SharedStack* arguments;     // currentArguments()
        std::uint32_t connectionId; // server side: currentConnectionId(); 0 on the client
    };

    /// This thread's own initiator link of one connection.
    struct RegistryEntry final
    {
        std::uint64_t connectionSerial;
        std::weak_ptr<Connection> connection; // identity check; never extends the connection's life
        std::weak_ptr<Link> link;             // the connection's link table owns the link
    };

    /// Stacks this thread reuses for its requests on one connection at one depth.
    struct CachedStacks final
    {
        std::uint64_t connectionSerial;
        std::uint32_t depth;
        std::uint32_t leases;               // live CallStacksLease objects; never pruned while > 0
        std::unique_ptr<CallStacks> stacks; // capacity: the connection's stackBytes
    };

    /// Transport state of one thread, used by that thread only. It is freed when the thread exits.
    struct ThreadState final
    {
        std::uint64_t forkGeneration;             // currentForkGeneration() when the state was created
        std::vector<DispatchEntry> dispatchStack; // capacity MaxFrameDepth + 1 from creation
        std::vector<RegistryEntry> registry;      // capacity 4 from creation
        std::vector<CachedStacks> stacks;         // capacity 4 from creation
        std::uint32_t activeCalls;                // call() frames in progress on this thread
        std::uint64_t libraryOwnerSerial; // ServerCore or Connection that started this library thread; 0 otherwise
        LibraryRole libraryRole;          // None on threads the library did not start
    };

    /// Returns the calling thread's state, creating it on first use. Throws RpcError (RuntimeError, "thread is
    /// exiting") once the thread-exit hook ran, for example in a thread_local destructor that runs after it, and
    /// std::bad_alloc when the state cannot be allocated.
    MPCABI_API ThreadState& threadState();

    /// Returns the calling thread's state, or null when it has none; never creates one. For close and cleanup paths.
    MPCABI_API ThreadState* threadStateIfAny() noexcept;

    /// Whether the thread-exit hook ran on the calling thread: the state is gone and calls fail. The destructors of
    /// thread_locals constructed before the thread's state run after the hook and see it. With mpcabi as a Windows
    /// DLL, so do all those of the executable: Windows runs a thread's exit in the DLLs first, the executable last.
    MPCABI_API bool threadExiting() noexcept;

    /// The entry of connection `serial` in the registry of `state`, or null.
    MPCABI_API RegistryEntry* findRegistryEntry(ThreadState& state, std::uint64_t serial) noexcept;

    /// Drops every registry entry whose connection or link is gone or whose link is closed, with the unleased cached
    /// stacks of its connection. Never allocates. Call it only while no call of the thread is in progress but the
    /// caller's.
    MPCABI_API void pruneRegistry(ThreadState& state) noexcept;

    /// Drops the registry entry of connection `serial` and the unleased cached stacks of that connection. Returns the
    /// entry's link while it still exists, or null.
    MPCABI_API std::shared_ptr<Link> forgetConnection(ThreadState& state, std::uint64_t serial) noexcept;

    /// Allocates the state of a library thread on the thread that starts it, so that an allocation failure reaches
    /// the caller. The new thread installs it with adoptThreadState().
    MPCABI_API std::unique_ptr<ThreadState> makeLibraryThreadState(std::uint64_t ownerSerial, LibraryRole role);

    /// Installs `state` as the calling thread's state. A thread that already has one keeps it and takes over the
    /// owner serial and role of `state`; an exiting thread drops `state`.
    MPCABI_API void adoptThreadState(std::unique_ptr<ThreadState> state) noexcept;

    /// Views of the calling thread's state for tests.
    struct MPCABI_API ThreadStateTestAccess final
    {
        /// Entries of the link registry; 0 without state.
        static std::size_t registryEntryCount() noexcept;

        /// Cached stack sets; 0 without state.
        static std::size_t cachedStackCount() noexcept;

        /// Whether the thread-exit hook is registered for this thread.
        static bool exitHookArmed() noexcept;

        /// Whether the thread-exit hook ran.
        static bool exiting() noexcept;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
