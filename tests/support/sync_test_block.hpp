// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Shared-memory layout used by the synchronization tests and their child process (mpcabi_sync_child).

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mpcabi/os/liveness.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/thread/shared_mutex.hpp>
#include <mpcabi/thread/wait_word.hpp>
#include <new>
#include <string>

namespace mpcabi::test
{

    struct SyncTestBlock final
    {
        /// Child to parent: the child reached its next step.
        mpcabi::thread::SharedWaitWord ready;

        /// Parent to child: continue.
        mpcabi::thread::SharedWaitWord go;

        /// Child to parent: finished.
        mpcabi::thread::SharedWaitWord done;

        /// Mutex a child locks before it gets killed.
        mpcabi::thread::SharedMutexWord mutex;

        /// Identity the child publishes before `ready`.
        std::uint64_t childProcessId;
        std::uint64_t childPidNamespace;
        std::uint64_t childStartToken;
    };

    constexpr std::uint32_t ChildTokenRole = 0U;
    constexpr std::uint32_t ParentTokenRole = 1U;

    constexpr std::uint32_t ReadyRole = 0U;
    constexpr std::uint32_t GoRole = 1U;
    constexpr std::uint32_t DoneRole = 2U;
    constexpr std::uint32_t MutexRole = 3U;

    /// Size of the shared object holding a SyncTestBlock; larger than a page so Windows reports it exactly.
    constexpr std::size_t SyncTestBlockBytes = 65536U;

    /// Wake mode of the block's words unless a test picks another: each word has one sleeper at a time.
    constexpr mpcabi::thread::WakeMode SyncTestWakeMode = mpcabi::thread::WakeMode::SingleSleeper;

    /// Command-line spelling of a wake mode, for the child process.
    inline const char* wakeModeArgument(const mpcabi::thread::WakeMode mode) noexcept
    {
        return (mode == mpcabi::thread::WakeMode::Broadcast) ? "broadcast" : "single";
    }

    /// Outcome of waitForChange().
    struct ChangeWait final
    {
        /// Last value read from the word.
        std::uint32_t value;

        /// True when the change was not seen before the deadline. A wake that never reaches the sleeper ends up
        /// here even when the value changed: the sleeper only reads the new value once its sleep times out.
        bool timedOut;

        /// True when a wait returned WaitResult::Failed: the handle broke and the sleep ended early, whether or not
        /// the word changed.
        bool failed;
    };

    /// Sleeps on `ref` until its word differs from `seen`, `timeout` passes or a wait fails.
    inline ChangeWait waitForChange(mpcabi::thread::SharedWaitWordRef& ref, const std::uint32_t seen,
                                    const std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::uint32_t value = ref.value().load(std::memory_order_acquire);
        mpcabi::thread::WaitResult result = mpcabi::thread::WaitResult::Woken;
        while ((value == seen) && (result == mpcabi::thread::WaitResult::Woken))
        {
            result = ref.wait(seen, deadline);
            value = ref.value().load(std::memory_order_acquire);
        }
        return ChangeWait{ref.value().load(std::memory_order_acquire), std::chrono::steady_clock::now() >= deadline,
                          result == mpcabi::thread::WaitResult::Failed};
    }

    /// Stores `value` in the word of `ref` and wakes its sleepers. Returns false when the wake failed.
    inline bool publish(mpcabi::thread::SharedWaitWordRef& ref, const std::uint32_t value)
    {
        ref.value().store(value, std::memory_order_release);
        return ref.wakeAll();
    }

} // namespace mpcabi::test
