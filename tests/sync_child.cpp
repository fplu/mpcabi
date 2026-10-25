// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Child process of the synchronization tests. Usage: mpcabi_sync_child <command> <block object name> [arguments]
// Commands: wake [single|broadcast], hold-mutex, hold-token, hold-heap <heap name> <clean|corrupt>.
// Exit codes: 0 success, 2 usage error, 3 timeout, 4 exception.

#include "support/sync_test_block.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mpcabi/heap/detail/testing.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/os/liveness.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/os/virtual_memory.hpp>
#include <mpcabi/thread/shared_mutex.hpp>
#include <mpcabi/thread/wait_word.hpp>
#include <string>
#include <thread>

namespace
{
    constexpr std::chrono::milliseconds StepTimeout{20000};

    mpcabi::os::SharedMemoryOptions keepDescriptor() noexcept
    {
        mpcabi::os::SharedMemoryOptions options{};
        options.keepDescriptor = true;
        return options;
    }

    struct Block final
    {
        explicit Block(const char* const name, const mpcabi::thread::WakeMode mode = mpcabi::test::SyncTestWakeMode)
            : memory{mpcabi::os::SharedMemory::openExisting(name, mpcabi::test::SyncTestBlockBytes, keepDescriptor())},
              block{static_cast<mpcabi::test::SyncTestBlock*>(memory.data())},
              ready{block->ready, name, mpcabi::test::ReadyRole, mpcabi::thread::WaitWordSide::Opener, mode},
              go{block->go, name, mpcabi::test::GoRole, mpcabi::thread::WaitWordSide::Opener, mode},
              done{block->done, name, mpcabi::test::DoneRole, mpcabi::thread::WaitWordSide::Opener, mode}
        {
        }

        mpcabi::os::SharedMemory memory;
        mpcabi::test::SyncTestBlock* block;
        mpcabi::thread::SharedWaitWordRef ready;
        mpcabi::thread::SharedWaitWordRef go;
        mpcabi::thread::SharedWaitWordRef done;
    };

    /// Reports readiness, sleeps until the parent says go, then reports completion. Go counts only when the parent's
    /// wake ended the sleep: reading it after the deadline means the wake was lost, and a failed wait saw no wake.
    int wakeRoundTrip(const char* const blockName, const mpcabi::thread::WakeMode mode)
    {
        Block block{blockName, mode};
        mpcabi::test::publish(block.ready, 1U);
        const mpcabi::test::ChangeWait go = mpcabi::test::waitForChange(block.go, 0U, StepTimeout);
        if ((go.value == 0U) || go.timedOut || go.failed)
        {
            return 3;
        }
        mpcabi::test::publish(block.done, 1U);
        return 0;
    }

    [[noreturn]] void sleepUntilKilled()
    {
        for (;;)
        {
            std::this_thread::sleep_for(std::chrono::seconds{1});
        }
    }

    /// Locks the block mutex, reports readiness and waits to be killed while holding it.
    int holdMutex(const char* const blockName)
    {
        Block block{blockName};
        mpcabi::thread::SharedMutexRef mutex{block.block->mutex, blockName, mpcabi::test::MutexRole};
        if (mutex.lock() == mpcabi::thread::LockResult::Poisoned)
        {
            return 3;
        }
        mpcabi::test::publish(block.ready, 1U);
        sleepUntilKilled();
    }

    void publishIdentity(Block& block) noexcept
    {
        const mpcabi::os::ProcessIdentity identity = mpcabi::os::currentProcessIdentity();
        block.block->childProcessId = identity.processId;
        block.block->childPidNamespace = identity.pidNamespace;
        block.block->childStartToken = identity.startToken;
    }

    /// Takes the child liveness token, reports readiness and waits to be killed.
    int holdLivenessToken(const char* const blockName)
    {
        Block block{blockName};
        mpcabi::os::LivenessToken token{block.memory, mpcabi::test::ChildTokenRole};
        publishIdentity(block);
        mpcabi::test::publish(block.ready, 1U);
        sleepUntilKilled();
    }

    /// Opens the heap, takes its lock (optionally breaking the allocator), reports readiness and waits to be killed.
    int holdHeapLock(const char* const blockName, const char* const heapName, const bool corrupt)
    {
        Block block{blockName};
        mpcabi::heap::ClientHeap heap{heapName};
        if (!mpcabi::heap::detail::HeapTestAccess::lockAndAbandon(heap.heap(), corrupt))
        {
            return 3;
        }
        mpcabi::test::publish(block.ready, 1U);
        sleepUntilKilled();
    }

    int run(const int argc, char** const argv)
    {
        if (argc < 3)
        {
            return 2;
        }
        const std::string command{argv[1]};
        const char* const blockName = argv[2];
        if (command == "wake")
        {
            const bool broadcast = (argc >= 4) && (std::strcmp(argv[3], "broadcast") == 0);
            return wakeRoundTrip(blockName, broadcast ? mpcabi::thread::WakeMode::Broadcast
                                                      : mpcabi::thread::WakeMode::SingleSleeper);
        }
        if (command == "hold-mutex")
        {
            return holdMutex(blockName);
        }
        if (command == "hold-token")
        {
            return holdLivenessToken(blockName);
        }
        if ((command == "hold-heap") && (argc >= 5))
        {
            return holdHeapLock(blockName, argv[3], std::strcmp(argv[4], "corrupt") == 0);
        }
        return 2;
    }
} // namespace

int main(int argc, char** argv)
{
    try
    {
        return run(argc, argv);
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "mpcabi_sync_child: %s\n", error.what());
        return 4;
    }
}
