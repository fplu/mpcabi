// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Threads the transport starts: their roles and the LibraryThread handle.

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/detail/settings.hpp>

#if !defined(_WIN32)
#include <pthread.h>
#endif

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

#if defined(_WIN32)
    /// The event a Windows library thread sets as its last step (LibraryThread::join()).
    struct LibraryThreadEnd;
#endif

    /// What a library thread does; None on threads the library did not start. The accept thread answers connects and
    /// the watchers relay link-request outcomes, so a call made on one of them fails with RpcError RuntimeError.
    enum class LibraryRole : std::uint32_t
    {
        None = 0U,
        Accept = 1U,          // accept thread of a server, "mpcabi-acc"
        ServerWatcher = 2U,   // N, one per server connection, "mpcabi-n"
        ServerResponder = 3U, // S_T, one per call link, "mpcabi-s"
        ClientWatcher = 4U,   // M, one per client connection, "mpcabi-m"
        ClientResponder = 5U  // D_E, one per callback link, "mpcabi-cb"
    };

    /// Name of the threads of `role`, at most 15 characters (the Linux limit); "mpcabi" for None.
    MPCABI_API const char* libraryThreadName(LibraryRole role) noexcept;

    /// Handle of a thread the transport starts.
    ///
    /// The thread installs a ThreadState that records `ownerSerial` and `role`, takes the name of its role, runs
    /// ThreadOptions::onStart, the body, then ThreadOptions::onExit after the body and its captures are destroyed. In a
    /// fork child that onStart made, the body does not run. Bodies handle their own failures; an exception that still
    /// escapes one is swallowed. POSIX starts the thread with every signal blocked but SIGSEGV, SIGBUS, SIGFPE, SIGILL,
    /// SIGTRAP and SIGSYS, so asynchronous signals go to the application's threads, and restores the caller's mask
    /// afterwards.
    ///
    /// The handle is not thread-safe: one owner joins or detaches it. Nothing joins implicitly: the destructor detaches
    /// a thread that was not joined and does nothing in a fork child, where the thread does not exist.
    class LibraryThread final
    {
      public:
        /// Creates a handle without a thread.
        LibraryThread() noexcept;

        /// Starts the thread. ThreadOptions::stackBytes is a reservation on Windows and is raised to PTHREAD_STACK_MIN
        /// on POSIX. Throws RpcError Exhausted when the thread or its state cannot be created, and RpcError
        /// InvalidArgument when Windows cannot take the stack size.
        MPCABI_API LibraryThread(LibraryRole role, std::uint64_t ownerSerial, const ThreadOptions& options,
                                 std::function<void()> body);

        MPCABI_API ~LibraryThread() noexcept;

        LibraryThread(const LibraryThread&) = delete;
        LibraryThread& operator=(const LibraryThread&) = delete;

        MPCABI_API LibraryThread(LibraryThread&& other) noexcept;

        /// Detaches the thread this handle had, as the destructor does, then takes `other`'s.
        LibraryThread& operator=(LibraryThread&& other) noexcept;

        /// Whether the handle has a thread that was neither joined nor detached.
        MPCABI_API bool joinable() const noexcept;

        /// Whether the calling thread is this handle's thread.
        MPCABI_API bool isCurrentThread() const noexcept;

        /// Waits for the thread to end. On Windows it waits until the thread ran ThreadOptions::onExit and has only its
        /// exit left: exiting takes the loader lock, which a joining thread_local destructor holds. Returns at once
        /// without a joinable thread, and in a fork child. Throws RpcError RuntimeError when called on the thread
        /// itself, and RpcError OsError when the wait fails.
        MPCABI_API void join();

        /// Lets the thread end on its own.
        MPCABI_API void detach() noexcept;

      private:
        /// Detaches a joinable thread, except in a fork child.
        void release() noexcept;

#if defined(_WIN32)
        /// HANDLE from _beginthreadex; join() and detach() close it.
        void* handle_;

        /// Thread id, for isCurrentThread().
        unsigned long threadId_;

        /// Shared with the thread, which sets it as its last step.
        std::shared_ptr<LibraryThreadEnd> end_;
#else
        pthread_t handle_;
#endif

        /// currentForkGeneration() when the thread started.
        std::uint64_t forkGeneration_;

        bool joinable_;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
