// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares process-local mutex primitives used by mpcabi.

#pragma once

namespace mpcabi::thread
{

    /// Owns a process-local priority-aware mutex.
    ///
    /// Construction validates and configures the native mutex object. Locking, try-locking, and unlocking are noexcept;
    /// native failures after construction are treated as broken invariants and terminate the process.
    class LocalMutex final
    {
      public:
        /// Creates a configured local mutex.
        LocalMutex();

        /// Releases the native mutex object.
        ~LocalMutex() noexcept;

        LocalMutex(const LocalMutex&) = delete;
        LocalMutex& operator=(const LocalMutex&) = delete;
        LocalMutex(LocalMutex&&) = delete;
        LocalMutex& operator=(LocalMutex&&) = delete;

        /// Locks the mutex. Native failures after construction terminate.
        void lock() noexcept;

        /// Attempts to lock the mutex without blocking. Native failures after construction terminate.
        bool try_lock() noexcept;

        /// Unlocks the mutex. Native failures after construction terminate.
        void unlock() noexcept;

      private:
        struct Native;

        /// Owned platform-specific native mutex state.
        Native* native_;
    };

    /// Minimal RAII guard for mutex types whose lock and unlock operations are noexcept.
    template <typename TMutex>
    class LockGuard final
    {
      public:
        /// Locks the referenced mutex.
        explicit LockGuard(TMutex& mutex) noexcept : mutex_{mutex}
        {
            mutex_.lock();
        }

        /// Unlocks the referenced mutex.
        ~LockGuard() noexcept
        {
            mutex_.unlock();
        }

        LockGuard(const LockGuard&) = delete;
        LockGuard& operator=(const LockGuard&) = delete;

      private:
        /// Guarded mutex.
        TMutex& mutex_;
    };

    /// Guard type for LocalMutex.
    using LocalMutexGuard = LockGuard<LocalMutex>;

} // namespace mpcabi::thread
