// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Internal helpers for process-shared synchronization initialization.

#pragma once

#include <atomic>
#include <cstdint>
#include <mpcabi/thread/shared_sync.hpp>
#include <new>
#include <thread>

namespace mpcabi::thread::detail
{

    /// Atomic states used by process-shared synchronization words during one-time initialization.
    enum class SharedSyncInitializationState : std::uint32_t
    {
        Uninitialized = 0U,
        Initialized = 1U,
        Initializing = 2U
    };

    /// Returns the integer representation stored in shared-sync initialization atomics.
    constexpr std::uint32_t sharedSyncInitializationStateValue(
        const SharedSyncInitializationState state) noexcept
    {
        return static_cast<std::uint32_t>(state);
    }

    /// Reconstructs an initialization marker in freshly mapped shared storage.
    inline void prepareSharedSyncInitialization(std::atomic<std::uint32_t>& initialized) noexcept
    {
        new (&initialized) std::atomic<std::uint32_t>{
            sharedSyncInitializationStateValue(SharedSyncInitializationState::Uninitialized)};
    }

    /// Returns true when this process acquired initialization ownership.
    inline bool tryBeginSharedSyncInitialization(std::atomic<std::uint32_t>& initialized) noexcept
    {
        std::uint32_t expected = sharedSyncInitializationStateValue(SharedSyncInitializationState::Uninitialized);
        return initialized.compare_exchange_strong(
            expected, sharedSyncInitializationStateValue(SharedSyncInitializationState::Initializing),
            std::memory_order_acq_rel, std::memory_order_acquire);
    }

    /// Returns true while another process or thread is still initializing the word.
    inline bool isSharedSyncInitializing(const std::atomic<std::uint32_t>& initialized) noexcept
    {
        return initialized.load(std::memory_order_acquire) ==
               sharedSyncInitializationStateValue(SharedSyncInitializationState::Initializing);
    }

    /// Waits until the process or thread that owns initialization leaves the initializing state.
    inline void waitUntilSharedSyncInitializationComplete(const std::atomic<std::uint32_t>& initialized) noexcept
    {
        while (isSharedSyncInitializing(initialized))
        {
            std::this_thread::yield();
        }
    }

    /// Returns true when this process must initialize the word; otherwise waits for the current initializer.
    inline bool beginSharedSyncInitialization(std::atomic<std::uint32_t>& initialized) noexcept
    {
        for (;;)
        {
            if (tryBeginSharedSyncInitialization(initialized))
            {
                return true;
            }
            const std::uint32_t state = initialized.load(std::memory_order_acquire);
            if (state == sharedSyncInitializationStateValue(SharedSyncInitializationState::Initialized))
            {
                return false;
            }
            // Initializing means another actor owns construction. Uninitialized means a previous owner rolled back.
            // In both cases retry until either construction is published or this actor acquires ownership.
            std::this_thread::yield();
        }
    }

    /// Publishes a successfully initialized synchronization word.
    inline void publishSharedSyncInitialized(std::atomic<std::uint32_t>& initialized) noexcept
    {
        initialized.store(sharedSyncInitializationStateValue(SharedSyncInitializationState::Initialized),
                          std::memory_order_release);
    }

    /// Rolls an initialization marker back after construction failed.
    inline void publishSharedSyncUninitialized(std::atomic<std::uint32_t>& initialized) noexcept
    {
        initialized.store(sharedSyncInitializationStateValue(SharedSyncInitializationState::Uninitialized),
                          std::memory_order_release);
    }

    /// Reconstructs a shared mutex word in freshly mapped shared storage.
    inline void prepareSharedPriorityMutexWordStorage(SharedPriorityMutexWord& word) noexcept
    {
        prepareSharedSyncInitialization(word.initialized);
    }

    /// Reconstructs condition-variable bookkeeping atomics in freshly mapped shared storage.
    inline void prepareSharedConditionVariableCounters(SharedConditionVariableWord& word) noexcept
    {
        new (&word.waiters) std::atomic<std::uint32_t>{0U};
        new (&word.sequence) std::atomic<std::uint32_t>{0U};
    }

    /// Reconstructs a shared condition-variable word in freshly mapped shared storage.
    inline void prepareSharedConditionVariableWordStorage(SharedConditionVariableWord& word) noexcept
    {
        prepareSharedSyncInitialization(word.initialized);
        prepareSharedConditionVariableCounters(word);
    }

} // namespace mpcabi::thread::detail
