// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The block through which a heap test starts mpcabi_sync_child hold-heap, a process that opens the heap, takes its
// lock and reports readiness before the test kills it.

#pragma once

#include "sync_test_block.hpp"

#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/thread/wait_word.hpp>
#include <string>

namespace mpcabi::test
{

    /// Shared object with the wait words the child uses to report readiness. The child opens all three words, so
    /// this process creates them all.
    struct SyncChildBlock final
    {
        explicit SyncChildBlock(const std::string& objectName)
            : name{objectName}, memory{mpcabi::os::SharedMemory::createNew(objectName, SyncTestBlockBytes)},
              block{prepare(memory)},
              ready{block->ready, name.c_str(), ReadyRole, mpcabi::thread::WaitWordSide::Creator, SyncTestWakeMode},
              go{block->go, name.c_str(), GoRole, mpcabi::thread::WaitWordSide::Creator, SyncTestWakeMode},
              done{block->done, name.c_str(), DoneRole, mpcabi::thread::WaitWordSide::Creator, SyncTestWakeMode}
        {
        }

        static SyncTestBlock* prepare(mpcabi::os::SharedMemory& memory) noexcept
        {
            auto* const shared = static_cast<SyncTestBlock*>(memory.data());
            mpcabi::thread::initializeSharedWaitWord(shared->ready, 0U);
            mpcabi::thread::initializeSharedWaitWord(shared->go, 0U);
            mpcabi::thread::initializeSharedWaitWord(shared->done, 0U);
            return shared;
        }

        std::string name;
        mpcabi::os::SharedMemory memory;
        SyncTestBlock* block;
        mpcabi::thread::SharedWaitWordRef ready;
        mpcabi::thread::SharedWaitWordRef go;
        mpcabi::thread::SharedWaitWordRef done;
    };

} // namespace mpcabi::test
