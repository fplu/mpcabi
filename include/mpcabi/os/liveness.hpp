// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Peer liveness: a token that a live process holds, and a watch that reports when its holder is gone.

#pragma once

#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_memory.hpp>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    /// Identity of a process, for diagnostics and for choosing how to watch it.
    struct ProcessIdentity final
    {
        /// Operating-system process id; 0 when unknown.
        std::uint64_t processId;

        /// Linux: inode of `/proc/<pid>/ns/pid`, which identifies the pid namespace. 0 elsewhere or when unreadable.
        std::uint64_t pidNamespace;

        /// Tells a process from a later one that reuses its id. Linux: start time in clock ticks after boot
        /// (field 22 of `/proc/<pid>/stat`). Windows: creation time as a FILETIME value. 0 when unknown.
        std::uint64_t startToken;
    };

    /// Identity of the calling process.
    MPCABI_API ProcessIdentity currentProcessIdentity() noexcept;

    /// Liveness token number `role` of a shared object, held by one owner while it is alive and connected.
    ///
    /// Linux: an F_OFD_SETLK write lock on byte `role` of the object, taken through a descriptor that the token opens
    /// for itself (through /proc/self/fd, or by the object's name when that fails) and that nothing maps. The object
    /// must keep its descriptor (SharedMemoryOptions::keepDescriptor). The lock belongs to the token's open file
    /// description, whatever thread created it. The owner releases it by destroying the token; otherwise it lasts
    /// until the last copy of the token's descriptor is closed, so a dead process (zombie included) never holds it.
    ///
    /// Fork: a child forked without exec inherits a copy of the descriptor but cannot release the parent's lock: in
    /// the child, the destructor and closeInheritedCopy() only close the child's copy. The destructor unlocks only in
    /// the process whose identity (process id, pid namespace and start time, see ProcessIdentity) the token recorded
    /// when it took the lock, so a descendant in a nested pid namespace that got the owner's process id cannot unlock
    /// either. Where /proc does not give that whole identity, even the owner only closes its copy, and the lock lasts
    /// until the last copy is closed. While a child keeps a copy, the lock outlives the owner; the child's mappings and
    /// other descriptors of the object never hold it. A pthread_atfork child handler therefore calls
    /// closeInheritedCopy() on every inherited token.
    ///
    /// Windows: a named kernel mutex derived from the object's name and `role`, created and acquired by the calling
    /// thread. That thread owns the token: it must stay alive while the token is held and must destroy the token,
    /// because Windows releases the mutex (and watchers report the owner dead) when the owning thread exits.
    class MPCABI_API LivenessToken final
    {
      public:
        LivenessToken() noexcept;

        /// Takes the token. `access` supplies the Windows security descriptor of the mutex (the namespace is the
        /// object's). Throws os::Error when another owner holds the token or the OS call fails, and on Linux when
        /// neither /proc/self/fd nor the object's name opens the object again.
        LivenessToken(const SharedMemory& object, std::uint32_t role, const ObjectAccess& access = {});

        /// Releases the token: on Windows only from the owning thread, on Linux only in the process that took it and
        /// when /proc identifies that process. Elsewhere it only closes this process's handle or descriptor.
        ~LivenessToken() noexcept;

        LivenessToken(const LivenessToken&) = delete;
        LivenessToken& operator=(const LivenessToken&) = delete;
        LivenessToken(LivenessToken&& other) noexcept;
        LivenessToken& operator=(LivenessToken&& other) noexcept;

        bool valid() const noexcept;

#if !defined(_WIN32)
        /// Closes this process's copy of the token's descriptor without unlocking and leaves the token empty, so the
        /// destructor does nothing. For a child forked without exec: the parent keeps its lock. Async-signal-safe (one
        /// close()). Called by the owner, it gives up the lock only once no forked child holds a copy; owners destroy
        /// the token instead.
        void closeInheritedCopy() noexcept;
#endif

      private:
        void release() noexcept;

        /// Linux: the token's own descriptor of the object, carrying the lock. Windows: mutex handle.
        std::intptr_t handle_;

#if !defined(_WIN32)
        /// Process that took the lock; only it unlocks, and only when every field is known.
        ProcessIdentity owner_;
#endif

        std::uint32_t role_;
    };

    /// Watches the liveness token `peerRole` of a shared object, held by the peer.
    class MPCABI_API PeerWatch final
    {
      public:
        PeerWatch() noexcept;

        /// Linux: probes the token through the object's descriptor (the object must keep it). When `peer` names a
        /// process in the caller's pid namespace whose start token still matches, also opens a pidfd for it.
        /// Windows: opens the peer's liveness mutex. Throws os::Error when the descriptor is missing, or (Windows)
        /// when the peer never created its token or it no longer exists.
        PeerWatch(const SharedMemory& object, std::uint32_t peerRole, const ProcessIdentity& peer = {});

        ~PeerWatch() noexcept;

        PeerWatch(const PeerWatch&) = delete;
        PeerWatch& operator=(const PeerWatch&) = delete;
        PeerWatch(PeerWatch&& other) noexcept;
        PeerWatch& operator=(PeerWatch&& other) noexcept;

        /// Zero-timeout probe: false once the peer process died or released its token. Windows probes by acquiring
        /// and immediately releasing the mutex, so do not call it on the thread that owns the token.
        bool isAlive() noexcept;

#if defined(_WIN32)
        /// Handle of the peer liveness mutex. WaitForMultipleObjects reports WAIT_ABANDONED for it when the peer
        /// died and WAIT_OBJECT_0 when it released the token; either way the waiting thread now owns the mutex and
        /// releases it with ReleaseMutex.
        void* waitHandle() const noexcept;
#else
        /// pidfd of the peer process, readable once the process exited (zombie included), or -1 when none is open.
        int pidDescriptor() const noexcept;
#endif

      private:
        void release() noexcept;

        /// Linux: duplicated descriptor of the object. Windows: mutex handle.
        std::intptr_t handle_;

        /// Linux pidfd, or -1.
        std::intptr_t pidDescriptor_;

        std::uint32_t role_;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
