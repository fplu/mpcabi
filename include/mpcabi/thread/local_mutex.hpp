// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// A process-local mutex and its scoped lock.

#pragma once

#include <mpcabi/config.hpp>

namespace mpcabi::thread
{
    MPCABI_BEGIN_NAMESPACE

    /// Owns a process-local mutex: on POSIX a PTHREAD_PRIO_INHERIT mutex when mpcabi is configured with
    /// MPCABI_POSIX_PRIORITY_INHERITANCE=1 and the platform accepts it, a plain mutex otherwise; on Windows a critical
    /// section. A native failure after construction terminates the process.
    class MPCABI_API LocalMutex final
    {
      public:
        /// \throws SharedSyncError (POSIX) or os::Error (Windows) when the platform refuses the mutex
        LocalMutex();

        ~LocalMutex() noexcept;

        LocalMutex(const LocalMutex&) = delete;
        LocalMutex& operator=(const LocalMutex&) = delete;
        LocalMutex(LocalMutex&&) = delete;
        LocalMutex& operator=(LocalMutex&&) = delete;

        void lock() noexcept;

        /// Tries to lock the mutex without blocking; returns whether it did.
        bool try_lock() noexcept;

        void unlock() noexcept;

      private:
        struct Native;

        Native* native_;
    };

    /// Holds a mutex locked from construction to destruction, for mutex types whose lock() and unlock() are noexcept.
    template <typename TMutex>
    class LockGuard final
    {
      public:
        explicit LockGuard(TMutex& mutex) noexcept : mutex_{mutex}
        {
            mutex_.lock();
        }

        ~LockGuard() noexcept
        {
            mutex_.unlock();
        }

        LockGuard(const LockGuard&) = delete;
        LockGuard& operator=(const LockGuard&) = delete;

      private:
        TMutex& mutex_;
    };

    /// Guard type for LocalMutex.
    using LocalMutexGuard = LockGuard<LocalMutex>;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::thread
