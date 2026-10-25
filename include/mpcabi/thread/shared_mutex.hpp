// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Mutex in shared memory that reports the death of its owner.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/os/name.hpp>

namespace mpcabi::thread
{
    MPCABI_BEGIN_NAMESPACE

    /// Outcome of SharedMutexRef::lock().
    enum class LockResult : std::uint32_t
    {
        /// The caller holds the mutex.
        Acquired,

        /// The caller holds the mutex, but the previous owner died while holding it, so the data it protects may be
        /// half-updated. The caller checks that data, then calls markConsistent() to keep using the mutex or
        /// poison() to retire it. Unlocking without either retires it as well.
        OwnerDied,

        /// The mutex was retired. The caller does not hold it, and every later lock() returns Poisoned.
        Poisoned
    };

    /// Process-shared mutex word. Not recursive.
    ///
    /// POSIX: a process-shared PTHREAD_MUTEX_ROBUST pthread mutex stored in `native`; it uses PTHREAD_PRIO_INHERIT only
    /// when mpcabi is configured with MPCABI_POSIX_PRIORITY_INHERITANCE=1 and the platform accepts it. A
    /// priority-inheritance mutex works only between processes of its creator's pid namespace: the kernel finds the
    /// owner of a contended one by thread id, and each pid namespace numbers threads differently.
    /// Windows: a named kernel mutex derived from the object name and role; only `state` and `poisoned` are used.
    struct SharedMutexWord final
    {
        /// Initialization marker.
        std::atomic<std::uint32_t> state;

        /// Non-zero once the mutex is retired.
        std::atomic<std::uint32_t> poisoned;

        /// POSIX: non-zero when the mutex got PTHREAD_PRIO_INHERIT.
        std::uint32_t priorityInheritance;

        std::uint32_t reserved;

        /// POSIX: inode of the creator's pid namespace (/proc/self/ns/pid); 0 when unknown.
        std::uint64_t creatorPidNamespace;

        /// POSIX pthread_mutex_t storage.
        alignas(8) std::array<std::byte, 64U> native;
    };

    static_assert(std::atomic<std::uint32_t>::is_always_lock_free, "shared mutex words need lock-free atomics");
    static_assert(sizeof(SharedMutexWord) == 88U, "SharedMutexWord is part of shared layouts");

    /// Initializes `word` for its first use. Call once, from the process that creates the containing object, before the
    /// object is published. Throws SharedSyncError when the word is already initialized or the platform refuses the
    /// mutex.
    MPCABI_API void initializeSharedMutexWord(SharedMutexWord& word);

    /// Process-local handle on an initialized SharedMutexWord. Thread-safe; owner-death recovery state belongs to
    /// the thread holding the mutex.
    class MPCABI_API SharedMutexRef final
    {
      public:
        /// `objectName` and `role` name the Windows kernel mutex, the same way SharedWaitWordRef names its events;
        /// every process passes the same pair. POSIX ignores them. A null `objectName` limits the mutex to this
        /// process. Throws SharedSyncError when `word` is not initialized, or on POSIX when it uses priority
        /// inheritance and the calling process runs in another pid namespace than its creator (checked when both
        /// namespaces are known). Throws os::Error when the kernel mutex cannot be created or opened.
        SharedMutexRef(SharedMutexWord& word, const char* objectName, std::uint32_t role,
                       const os::ObjectAccess& access = {});

        ~SharedMutexRef() noexcept; // NOLINT(performance-trivially-destructible): Windows closes the mutex here

        SharedMutexRef(const SharedMutexRef&) = delete;
        SharedMutexRef& operator=(const SharedMutexRef&) = delete;
        SharedMutexRef(SharedMutexRef&&) = delete;
        SharedMutexRef& operator=(SharedMutexRef&&) = delete;

        /// Blocks until the mutex is acquired or found retired.
        [[nodiscard]] LockResult lock() noexcept;

        /// Releases the mutex. After OwnerDied without markConsistent(), retires it first.
        void unlock() noexcept;

        /// After OwnerDied: the protected data was checked, keep using the mutex. The caller still holds it.
        void markConsistent() noexcept;

        /// Retires the mutex and releases it. The caller must hold it.
        void poison() noexcept;

        /// True once the mutex is retired.
        bool poisoned() const noexcept;

      private:
        SharedMutexWord* word_;

        /// Windows kernel mutex handle.
        void* handle_;

        /// True from an OwnerDied lock until markConsistent(), poison() or unlock(). Every acquisition through this
        /// Ref sets it, so a holder that exited without deciding leaves no stale value. Only the holder touches it.
        bool inconsistent_;
    };

    /// Scoped lock that keeps the lock result. Releases the mutex on destruction when it still holds it.
    class MPCABI_API SharedMutexGuard final
    {
      public:
        explicit SharedMutexGuard(SharedMutexRef& mutex) noexcept;

        ~SharedMutexGuard() noexcept;

        SharedMutexGuard(const SharedMutexGuard&) = delete;
        SharedMutexGuard& operator=(const SharedMutexGuard&) = delete;

        LockResult result() const noexcept;

        /// False after Poisoned, poison() or unlock().
        bool ownsLock() const noexcept;

        /// See SharedMutexRef::markConsistent().
        void markConsistent() noexcept;

        /// Retires and releases the mutex.
        void poison() noexcept;

        /// Releases the mutex early.
        void unlock() noexcept;

      private:
        SharedMutexRef* mutex_;
        LockResult result_;
        bool owns_;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::thread
