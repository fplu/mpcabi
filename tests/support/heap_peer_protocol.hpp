// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Shared-memory block through which mpcabi_heap_multiprocess_tests (the parent) and mpcabi_heap_peer (the child)
// coordinate: one stage word in each direction and the addresses and values of heap blocks. The parent creates the
// block and the creator handles of its words before it starts the child, which opens them.

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/thread/wait_word.hpp>
#include <string>

namespace mpcabi::test
{

    /// Heap blocks one test exchanges at most.
    constexpr std::size_t HeapPeerSlotCount = 8U;

    /// Stage a side publishes when it gives up: the other side stops waiting.
    constexpr std::uint32_t HeapPeerFailedStage = 0xFFFFFFFFU;

    /// Added by the child to a value it writes back, so the parent can tell its write from its own.
    constexpr std::int32_t HeapPeerWriteBackOffset = 1000;

    struct HeapPeerBlock final
    {
        /// Child to parent: the last stage the child finished.
        mpcabi::thread::SharedWaitWord childStage;

        /// Parent to child: the last stage the parent finished.
        mpcabi::thread::SharedWaitWord parentStage;

        /// Heap block addresses, published by the process that allocated them.
        std::array<std::uint64_t, HeapPeerSlotCount> addresses;

        /// The values at those addresses.
        std::array<std::int32_t, HeapPeerSlotCount> values;
    };

    constexpr std::uint32_t HeapPeerChildStageRole = 0U;
    constexpr std::uint32_t HeapPeerParentStageRole = 1U;

    /// Size of the shared object holding a HeapPeerBlock; larger than a page so Windows reports it exactly.
    constexpr std::size_t HeapPeerBlockBytes = 65536U;

    static_assert(sizeof(HeapPeerBlock) <= HeapPeerBlockBytes, "the peer block must fit its shared object");

    /// One side's view of the block: the parent creates it with WaitWordSide::Creator before it starts the child, and
    /// the child opens it with WaitWordSide::Opener. Each word has one sleeper, the side it is addressed to.
    struct HeapPeerLink final
    {
        HeapPeerLink(const std::string& objectName, const mpcabi::thread::WaitWordSide side)
            : name{objectName}, memory{mapBlock(objectName, side)}, block{static_cast<HeapPeerBlock*>(memory.data())},
              childStage{block->childStage, name.c_str(), HeapPeerChildStageRole, side,
                         mpcabi::thread::WakeMode::SingleSleeper},
              parentStage{block->parentStage, name.c_str(), HeapPeerParentStageRole, side,
                          mpcabi::thread::WakeMode::SingleSleeper}
        {
        }

        /// Creates the zeroed block with both words at stage 0 (Creator), or maps the parent's block (Opener).
        static mpcabi::os::SharedMemory mapBlock(const std::string& objectName, const mpcabi::thread::WaitWordSide side)
        {
            if (side == mpcabi::thread::WaitWordSide::Opener)
            {
                return mpcabi::os::SharedMemory::openExisting(objectName, HeapPeerBlockBytes);
            }
            mpcabi::os::SharedMemory created = mpcabi::os::SharedMemory::createNew(objectName, HeapPeerBlockBytes);
            std::memset(created.data(), 0, HeapPeerBlockBytes);
            auto* const shared = static_cast<HeapPeerBlock*>(created.data());
            mpcabi::thread::initializeSharedWaitWord(shared->childStage, 0U);
            mpcabi::thread::initializeSharedWaitWord(shared->parentStage, 0U);
            return created;
        }

        std::string name;
        mpcabi::os::SharedMemory memory;
        HeapPeerBlock* block;
        mpcabi::thread::SharedWaitWordRef childStage;
        mpcabi::thread::SharedWaitWordRef parentStage;
    };

    /// Stores `stage` in the word of `ref` and wakes the other side. False when the wake failed.
    inline bool publishStage(mpcabi::thread::SharedWaitWordRef& ref, const std::uint32_t stage)
    {
        ref.value().store(stage, std::memory_order_release);
        return ref.wakeAll();
    }

    /// Sleeps until the word of `ref` reaches `stage`. False when the other side failed, `timeout` passed or the wait
    /// broke.
    inline bool waitForStage(mpcabi::thread::SharedWaitWordRef& ref, const std::uint32_t stage,
                             const std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;)
        {
            const std::uint32_t value = ref.value().load(std::memory_order_acquire);
            if (value == HeapPeerFailedStage)
            {
                return false;
            }
            if (value >= stage)
            {
                return true;
            }
            const mpcabi::thread::WaitResult result = ref.wait(value, deadline);
            if (result == mpcabi::thread::WaitResult::Failed)
            {
                return false;
            }
            if (result == mpcabi::thread::WaitResult::TimedOut)
            {
                const std::uint32_t last = ref.value().load(std::memory_order_acquire);
                return (last != HeapPeerFailedStage) && (last >= stage);
            }
        }
    }

} // namespace mpcabi::test
