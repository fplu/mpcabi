// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Heaps shared with mpcabi_heap_peer: this process owns them, the peer opens them and maps their segments through its
// fault backend; two userfaultfd cases instead let the peer try to create a heap where the backend cannot run, and
// suite SharedHeapCreation lets it create one and pause before publishing it, or fails a creation in this process.
// Suite MultiprocessFaultCrash, whose peers die on purpose, runs as a ctest entry of its own.
// Usage: mpcabi_heap_multiprocess_tests <heap peer> <sync child> [crash]
// Without "crash" every suite but MultiprocessFaultCrash runs; with it, only that suite.

#include "support/heap_addresses.hpp"
#include "support/heap_fault_backend.hpp"
#include "support/heap_peer_protocol.hpp"
#include "support/heap_sync_child.hpp"
#include "support/process.hpp"
#include "support/sanitizer.hpp"
#include "support/shared_memory_cleanup.hpp"
#include "support/sync_test_block.hpp"
#include "support/test_main.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <gtest/gtest.h>
#include <mpcabi/c_api.h>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/heap/detail/testing.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/os/detail/publication.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace
{
    std::string gHeapPeerExecutable{};
    std::string gSyncChildExecutable{};

    /// The suite whose peers die on purpose; it runs only with the "crash" argument.
    constexpr const char* CrashSuite = "MultiprocessFaultCrash";

    constexpr std::size_t SegmentBytes = 16384U;
    constexpr std::size_t MaxSegments = 4U;
    constexpr std::size_t ReservedBytes = MaxSegments * SegmentBytes;

    /// More than half the payload of a segment, so each allocation of this size takes a segment of its own.
    constexpr std::size_t SegmentFillBytes = 10000U;

    /// Longest wait for the peer's next stage.
    constexpr std::chrono::milliseconds StepTimeout{20000};

    constexpr std::chrono::milliseconds ExitTimeout{60000};

    bool sanitizerBuild() noexcept
    {
#if defined(MPCABI_TEST_SANITIZER_BUILD)
        return true;
#else
        return false;
#endif
    }

    /// A heap name that is unique to this test process.
    std::string heapName(const char* const suffix)
    {
        static const std::string testRunId = std::to_string(
            static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
            1000000000ULL);
        return std::string{"mpcabi.test.hmp."} + suffix + "." + testRunId;
    }

    /// `name` with 'n' appended up to `length` characters.
    std::string paddedName(std::string name, const std::size_t length)
    {
        if (name.size() < length)
        {
            name.append(length - name.size(), 'n');
        }
        return name;
    }

    std::uint64_t hashText(const char* const text) noexcept
    {
        std::uint64_t hash = 1469598103934665603ULL;
        for (std::size_t index = 0U; text[index] != '\0'; ++index)
        {
            hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(text[index]));
            hash *= 1099511628211ULL;
        }
        return hash;
    }

    /// A heap base derived from the test name, high in the address space: far from where either process places its
    /// own mappings, so the peer finds the owner's range free (address space layout randomization places those
    /// anywhere else). The first candidate that is free here wins.
    void* fixedHeapBase(const char* const testName)
    {
        constexpr std::uintptr_t firstBase = static_cast<std::uintptr_t>(0x540000000000ULL);
        // 16 MiB, a multiple of the base alignment on every platform.
        constexpr std::uintptr_t baseStride = static_cast<std::uintptr_t>(0x01000000ULL);
        const std::uint64_t hash = hashText(testName);
        for (std::uint64_t attempt = 0U; attempt < 16U; ++attempt)
        {
            const std::uintptr_t slot = static_cast<std::uintptr_t>((hash + attempt) & 0xFFULL);
            void* const candidate = mpcabi::detail::pointerFromAddress<void>(firstBase + (slot * baseStride));
            if (mpcabi::test::rangeIsFree(candidate, ReservedBytes))
            {
                return candidate;
            }
        }
        throw std::runtime_error{"no free base for the heap of " + std::string{testName}};
    }

    /// One test's heap name and fixed base, and the block it shares with its peer.
    struct PeerSetup final
    {
        /// `nameLength`, when not 0, pads the heap name to that many characters.
        explicit PeerSetup(const char* const testName, const std::size_t nameLength = 0U)
            : name{paddedName(heapName(testName), nameLength)}, base{fixedHeapBase(testName)},
              link{name + ".peer", mpcabi::thread::WaitWordSide::Creator}
        {
        }

        /// Removes the heap objects that a killed peer left in /dev/shm. Each test declares its setup first, so its
        /// heaps and peers are gone by then.
        ~PeerSetup()
        {
            mpcabi::test::unlinkSharedMemoryObjectsWithPrefix(name + ".heap.");
        }

        PeerSetup(const PeerSetup&) = delete;
        PeerSetup& operator=(const PeerSetup&) = delete;

        /// Creates the heap at `base`, with this process as its owner and `options` otherwise.
        mpcabi::heap::SharedHeap createHeap(mpcabi::heap::HeapOptions options = {}) const
        {
            options.fixedBaseAddress = base;
            mpcabi::heap::ServerHeap server{name, ReservedBytes, SegmentBytes, MaxSegments, options};
            return std::move(server.heap());
        }

        /// Publishes `value` and the int it holds in `slot`.
        void publish(const std::size_t slot, const int* const value) const noexcept
        {
            link.block->addresses[slot] = static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(value));
            link.block->values[slot] = *value;
        }

        /// Starts mpcabi_heap_peer in `mode` on this heap.
        mpcabi::test::ChildProcess start(const char* const mode) const
        {
            return mpcabi::test::ChildProcess{gHeapPeerExecutable, {mode, link.name, name}};
        }

        std::string name;
        void* base;
        mpcabi::test::HeapPeerLink link;
    };

    /// Throws unless the peer finishes `stage` in time, naming its exit code when it ended.
    void requirePeerStage(PeerSetup& setup, mpcabi::test::ChildProcess& peer, const std::uint32_t stage)
    {
        if (mpcabi::test::waitForStage(setup.link.childStage, stage, StepTimeout))
        {
            return;
        }
        const mpcabi::test::ProcessResult result = peer.waitForExit(std::chrono::milliseconds{5000});
        throw std::runtime_error{
            "the heap peer did not finish stage " + std::to_string(stage) +
            (result.exited ? (", exit code " + std::to_string(result.exitCode)) : std::string{", still running"})};
    }

    /// Tells the peer that this process finished `stage`.
    void finishStage(PeerSetup& setup, const std::uint32_t stage)
    {
        EXPECT_TRUE(mpcabi::test::publishStage(setup.link.parentStage, stage));
    }

    /// Allocates SegmentFillBytes, which takes a segment of its own, and stores `value` at its start.
    int* allocateFill(mpcabi::heap::SharedHeap& heap, const int value)
    {
        auto* const block = static_cast<int*>(heap.malloc(SegmentFillBytes));
        EXPECT_TRUE(block != nullptr);
        *block = value;
        return block;
    }

    /// Closes a C heap handle when the test ends, also when it fails.
    struct CHeapHandle final
    {
        CHeapHandle() = default;
        CHeapHandle(const CHeapHandle&) = delete;
        CHeapHandle& operator=(const CHeapHandle&) = delete;

        ~CHeapHandle()
        {
            if (handle != nullptr)
            {
                static_cast<void>(mpcabi_heap_close(handle));
            }
        }

        mpcabi_heap_handle* handle = nullptr;
    };

    /// Waits for `process` and throws unless it exited with `expected`.
    void requireExitCode(mpcabi::test::ChildProcess& process, const int expected, const char* const label)
    {
        const mpcabi::test::ProcessResult result = process.waitForExit(ExitTimeout);
        if (!result.exited)
        {
            throw std::runtime_error{std::string{label} + " timed out"};
        }
        if (result.exitCode != expected)
        {
            throw std::runtime_error{std::string{label} + " exited with " + std::to_string(result.exitCode) +
                                     ", expected " + std::to_string(expected)};
        }
    }

    /// True when no shared-memory object named `name` exists: opening it fails with NotFound.
    bool sharedObjectIsGone(const std::string& name)
    {
        try
        {
            static_cast<void>(mpcabi::os::SharedMemory::openExisting(name));
        }
        catch (const mpcabi::os::Error& error)
        {
            return error.kind() == mpcabi::os::ErrorKind::NotFound;
        }
        return false;
    }

    using Code = mpcabi::detail::LastErrorCode;

    /// The code and message of the HeapError that `action` throws; code None when it throws nothing.
    template <typename TAction>
    std::pair<Code, std::string> heapErrorOf(const TAction& action)
    {
        try
        {
            action();
        }
        catch (const mpcabi::heap::HeapError& error)
        {
            return {error.code(), error.what()};
        }
        return {Code::None, std::string{}};
    }

    /// Opens heap `name` with `openTimeout`, then closes it: heapErrorOf the open.
    std::pair<Code, std::string> openResult(const std::string& name, const std::chrono::milliseconds openTimeout)
    {
        mpcabi::heap::HeapOptions options{};
        options.openTimeout = openTimeout;
        return heapErrorOf([&]() { const mpcabi::heap::ClientHeap heap{name, options}; });
    }

    /// The status of mpcabi_heap_open of heap `name` with `openTimeoutMs`; a handle it opens is closed again.
    mpcabi_status cOpenStatus(const std::string& name, const std::uint32_t openTimeoutMs)
    {
        mpcabi_heap_options options;
        static_cast<void>(mpcabi_heap_options_init(&options, sizeof options));
        options.open_timeout_ms = openTimeoutMs;
        CHeapHandle heap{};
        return mpcabi_heap_open(name.c_str(), &options, &heap.handle);
    }

    /// Creates the heap of `setup` at its base, then closes it: heapErrorOf the creation.
    std::pair<Code, std::string> createResult(const PeerSetup& setup)
    {
        return heapErrorOf([&setup]() { static_cast<void>(setup.createHeap()); });
    }

    bool mentions(const std::string& text, const std::string& part)
    {
        return text.find(part) != std::string::npos;
    }

    /// Starts the peer in `mode`, which creates the heap of `setup` at its base, published in slot 0, and waits until
    /// the peer paused that creation: segment 0 exists, the heap is not published (stage 1).
    mpcabi::test::ChildProcess startPausedCreation(PeerSetup& setup, const char* const mode)
    {
        setup.link.block->addresses[0] = static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(setup.base));
        mpcabi::test::ChildProcess peer = setup.start(mode);
        requirePeerStage(setup, peer, 1U);
        return peer;
    }

    /// Lets the paused peer publish its heap and waits until it did (stage 2).
    void finishPausedCreation(PeerSetup& setup, mpcabi::test::ChildProcess& peer)
    {
        finishStage(setup, 1U);
        requirePeerStage(setup, peer, 2U);
    }

    /// Tells the peer that this process is done with its heap (stage 2) and waits for it to exit.
    void endPausedCreation(PeerSetup& setup, mpcabi::test::ChildProcess& peer)
    {
        finishStage(setup, 2U);
        requireExitCode(peer, EXIT_SUCCESS, "creating peer");
    }

#if !defined(_WIN32)
    /// Forces the named, non-atomic creation path in this process while it lives.
    class NonAtomicPublication final
    {
      public:
        NonAtomicPublication() noexcept
        {
            mpcabi::os::detail::setPublicationModeForTest(mpcabi::os::detail::PublicationMode::NonAtomic);
        }

        ~NonAtomicPublication()
        {
            mpcabi::os::detail::setPublicationModeForTest(mpcabi::os::detail::PublicationMode::Automatic);
        }

        NonAtomicPublication(const NonAtomicPublication&) = delete;
        NonAtomicPublication& operator=(const NonAtomicPublication&) = delete;
    };
#endif

    /// Waits for `process` and throws unless a SIGSEGV (POSIX) or an access violation (Windows) ended it, the way an
    /// unhandled invalid access ends a process: not an abort, not an exit, and not before the peer finished stage 1,
    /// right before its access.
    void requireAccessViolation(PeerSetup& setup, mpcabi::test::ChildProcess& process, const char* const label)
    {
        const mpcabi::test::ProcessResult result = process.waitForExit(ExitTimeout);
        if (!result.exited)
        {
            throw std::runtime_error{std::string{label} + " timed out"};
        }
#if defined(_WIN32)
        constexpr std::uint32_t accessViolation = 0xC0000005U;
        const bool violated = static_cast<std::uint32_t>(result.exitCode) == accessViolation;
#else
        // process_posix.cpp reports a death by signal as 128 + the signal number.
        const bool violated = result.exitCode == (128 + SIGSEGV);
#endif
        if (!violated)
        {
            throw std::runtime_error{std::string{label} + " ended with " + std::to_string(result.exitCode) +
                                     ", not with an access violation"};
        }
        if (setup.link.childStage.value().load(std::memory_order_acquire) != 1U)
        {
            throw std::runtime_error{std::string{label} + " crashed before its access"};
        }
    }
} // namespace

TEST(MultiprocessFaultMapping, MapsCommittedHeapSegmentOnFault)
{
    PeerSetup setup{"fault_positive"};
    mpcabi::heap::SharedHeap heap = setup.createHeap();
    auto* const value = static_cast<int*>(heap.malloc(sizeof(int)));
    *value = 73;
    setup.publish(0U, value);
    // The peer opens the heap, unmaps segment 0 again and reads the value through its fault backend.
    mpcabi::test::ChildProcess peer = setup.start("fault-client");
    requireExitCode(peer, EXIT_SUCCESS, "fault client");
    heap.free(value);
}

#if defined(MPCABI_LINUX_FAULT_BACKEND_SIGNAL)
TEST(MultiprocessFaultMapping, SignalHookChainsToThePreviousHandler)
{
    PeerSetup setup{"chain_previous"};
    mpcabi::heap::SharedHeap heap = setup.createHeap();
    auto* const value = static_cast<int*>(heap.malloc(sizeof(int)));
    *value = 6;
    setup.publish(0U, value);
    // The peer's own SIGSEGV handler, replaced by the hook, ends the peer with 42 when the hook passed it the fault
    // outside the heap with its mask in force, and with 43 when it saw anything else.
    mpcabi::test::ChildProcess peer = setup.start("chain-previous");
    requireExitCode(peer, 42, "chaining peer");
    heap.free(value);
}
#endif

TEST(MultiprocessSharedHeap, OpenerSeesSegmentsCreatedAfterOpen)
{
    PeerSetup setup{"segments_after_open"};
    mpcabi::heap::SharedHeap heap = setup.createHeap();
    mpcabi::test::ChildProcess peer = setup.start("follow-growth");
    // The peer opened the heap while it had segment 0 only.
    requirePeerStage(setup, peer, 1U);
    std::vector<int*> values{};
    for (std::size_t index = 0U; index < MaxSegments; ++index)
    {
        values.push_back(allocateFill(heap, 100 + static_cast<int>(index)));
        setup.publish(index, values.back());
    }
    EXPECT_EQ(heap.segmentCount(), MaxSegments);
    finishStage(setup, 1U);
    // The peer read segments 3, 1 and 2 through its fault backend and wrote to them.
    requirePeerStage(setup, peer, 2U);
    requireExitCode(peer, EXIT_SUCCESS, "growth follower");
    EXPECT_EQ(*values[0], 100);
    for (std::size_t index = 1U; index < MaxSegments; ++index)
    {
        EXPECT_EQ(*values[index], 100 + static_cast<int>(index) + mpcabi::test::HeapPeerWriteBackOffset);
    }
    for (int* const value : values)
    {
        heap.free(value);
    }
    EXPECT_TRUE(heap.checkInvariants());
}

TEST(MultiprocessSharedHeap, ConcurrentFirstTouchInAnOpener)
{
    PeerSetup setup{"concurrent_first_touch"};
    mpcabi::heap::SharedHeap heap = setup.createHeap();
    mpcabi::test::ChildProcess peer = setup.start("concurrent-touch");
    requirePeerStage(setup, peer, 1U);
    int* const inSegment0 = allocateFill(heap, 1);
    int* const inSegment1 = allocateFill(heap, 4242);
    EXPECT_EQ(heap.segmentCount(), 2U);
    setup.publish(0U, inSegment1);
    finishStage(setup, 1U);
    // Four threads of the peer touched segment 1 together, the first time any code there touched it.
    requireExitCode(peer, EXIT_SUCCESS, "concurrent toucher");
    heap.free(inSegment1);
    heap.free(inSegment0);
    EXPECT_TRUE(heap.checkInvariants());
}

TEST(MultiprocessSharedHeap, OpenerFreesABlockInASegmentCreatedAfterOpen)
{
    PeerSetup setup{"free_after_open"};
    mpcabi::heap::SharedHeap heap = setup.createHeap();
    mpcabi::test::ChildProcess peer = setup.start("free-new-segment");
    requirePeerStage(setup, peer, 1U);
    int* const inSegment0 = allocateFill(heap, 1);
    int* const inSegment1 = allocateFill(heap, 2);
    EXPECT_EQ(heap.segmentCount(), 2U);
    setup.publish(0U, inSegment1);
    finishStage(setup, 1U);
    requireExitCode(peer, EXIT_SUCCESS, "freeing peer");
    // The peer's free gave the block back to segment 1: the next block of that size takes its place there.
    void* const again = heap.malloc(SegmentFillBytes);
    EXPECT_TRUE(again == inSegment1);
    EXPECT_EQ(heap.segmentCount(), 2U);
    EXPECT_TRUE(heap.checkInvariants());
    heap.free(again);
    heap.free(inSegment0);
}

TEST(MultiprocessSharedHeap, CHandleOpenerFollowsOwnerGrowth)
{
    PeerSetup setup{"c_handle_growth"};
    mpcabi_heap_options options;
    EXPECT_EQ(mpcabi_heap_options_init(&options, sizeof options), mpcabi_status_ok);
    options.fixed_base_address = mpcabi::detail::addressFromPointer(setup.base);
    CHeapHandle heap{};
    EXPECT_EQ(mpcabi_heap_create(setup.name.c_str(), ReservedBytes, SegmentBytes, MaxSegments, &options, &heap.handle),
              mpcabi_status_ok);
    mpcabi::test::ChildProcess peer = setup.start("c-follow-growth");
    // The peer opened the heap through the C API while it had segment 0 only.
    requirePeerStage(setup, peer, 1U);
    auto* const inSegment0 = static_cast<int*>(mpcabi_heap_malloc(heap.handle, SegmentFillBytes));
    auto* const inSegment1 = static_cast<int*>(mpcabi_heap_malloc(heap.handle, SegmentFillBytes));
    auto* const inSegment2 = static_cast<int*>(mpcabi_heap_malloc(heap.handle, SegmentFillBytes));
    EXPECT_TRUE((inSegment0 != nullptr) && (inSegment1 != nullptr) && (inSegment2 != nullptr));
    *inSegment1 = 21;
    *inSegment2 = 22;
    setup.publish(0U, inSegment1);
    setup.publish(1U, inSegment2);
    finishStage(setup, 1U);
    // The C handle took the fault backend, so the peer read both segments on touch; then it wrote to segment 1 and
    // freed the block in segment 2.
    requirePeerStage(setup, peer, 2U);
    requireExitCode(peer, EXIT_SUCCESS, "C handle opener");
    EXPECT_EQ(*inSegment1, 21 + mpcabi::test::HeapPeerWriteBackOffset);
    void* const again = mpcabi_heap_malloc(heap.handle, SegmentFillBytes);
    EXPECT_TRUE(again == inSegment2);
    EXPECT_EQ(mpcabi_heap_free(heap.handle, again), mpcabi_status_ok);
    EXPECT_EQ(mpcabi_heap_free(heap.handle, inSegment1), mpcabi_status_ok);
    EXPECT_EQ(mpcabi_heap_free(heap.handle, inSegment0), mpcabi_status_ok);
}

TEST(MultiprocessSharedHeap, RecoveryKeepsAHeapAnOpenerMappedLazily)
{
    PeerSetup setup{"lazy_recovery"};
    mpcabi::heap::SharedHeap heap = setup.createHeap();
    mpcabi::test::ChildProcess peer = setup.start("lazy-recovery");
    requirePeerStage(setup, peer, 1U);
    int* const inSegment0 = allocateFill(heap, 1);
    int* const inSegment1 = allocateFill(heap, 4711);
    setup.publish(0U, inSegment1);
    finishStage(setup, 1U);
    // The peer mapped segment 1 through its fault backend. Recovery there must check the segment through that
    // mapping; mapping it a second time failed on Windows and retired a consistent heap.
    requirePeerStage(setup, peer, 2U);

    // Another opener dies holding the heap lock.
    mpcabi::test::SyncChildBlock block{setup.name + ".ready"};
    mpcabi::test::ChildProcess holder{gSyncChildExecutable, {"hold-heap", block.name, setup.name, "clean"}};
    const mpcabi::test::ChangeWait ready = mpcabi::test::waitForChange(block.ready, 0U, StepTimeout);
    EXPECT_EQ(ready.value, 1U);
    EXPECT_FALSE(ready.timedOut);
    EXPECT_FALSE(ready.failed);
    holder.kill();
    EXPECT_TRUE(holder.waitForExit(ExitTimeout).exited);

    // The peer allocates first, so it recovers the lock, and keeps the heap.
    finishStage(setup, 2U);
    requirePeerStage(setup, peer, 3U);
    requireExitCode(peer, EXIT_SUCCESS, "recovering opener");

    // The owner allocates without an error: the heap was not retired.
    mpcabi::detail::clearLastError();
    void* const after = heap.malloc(64U);
    EXPECT_TRUE(after != nullptr);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::None);
    EXPECT_EQ(*inSegment1, 4711);
    heap.free(after);
    heap.free(inSegment1);
    heap.free(inSegment0);
    EXPECT_TRUE(heap.checkInvariants());
}

TEST(SharedHeapApi, OpenerCannotGrowAndSaysWhy)
{
    PeerSetup setup{"opener_cannot_grow"};
    mpcabi::heap::SharedHeap heap = setup.createHeap();
    // Segment 0, the only one, holds a block, so it has no room for the largest allocation.
    int* const inSegment0 = allocateFill(heap, 1);
    EXPECT_EQ(heap.segmentCount(), 1U);
    mpcabi::test::ChildProcess peer = setup.start("cannot-grow");
    requireExitCode(peer, EXIT_SUCCESS, "opener");
    // The opener added no segment; the owner adds one for the same allocation.
    EXPECT_EQ(heap.segmentCount(), 1U);
    void* const largest = heap.malloc(heap.maxAllocationBytes());
    EXPECT_TRUE(largest != nullptr);
    EXPECT_EQ(heap.segmentCount(), 2U);
    heap.free(largest);
    heap.free(inSegment0);
}

TEST(SharedHeapNames, LongestNameWorks)
{
    PeerSetup setup{"longest_name", mpcabi::heap::MaxHeapNameLength};
    EXPECT_EQ(setup.name.size(), mpcabi::heap::MaxHeapNameLength);
    mpcabi::heap::SharedHeap heap = setup.createHeap();
    EXPECT_TRUE(std::string{heap.name()} == setup.name);
    std::vector<int*> values{};
    for (std::size_t index = 0U; index < 3U; ++index)
    {
        values.push_back(allocateFill(heap, 300 + static_cast<int>(index)));
        setup.publish(index, values.back());
    }
    EXPECT_EQ(heap.segmentCount(), 3U);
    // The peer opens the heap by its name and maps the three segments by theirs, which are longer.
    mpcabi::test::ChildProcess peer = setup.start("use-heap");
    requireExitCode(peer, EXIT_SUCCESS, "opener");
    for (std::size_t index = 0U; index < values.size(); ++index)
    {
        EXPECT_EQ(*values[index], 300 + static_cast<int>(index) + mpcabi::test::HeapPeerWriteBackOffset);
        heap.free(values[index]);
    }
    EXPECT_TRUE(heap.checkInvariants());
}

#if defined(_WIN32)
namespace
{
    /// True when this process can open the section `name` with every right.
    bool opensSectionWithFullAccess(const std::string& name)
    {
        HANDLE const section = ::OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
        if (section == nullptr)
        {
            return false;
        }
        static_cast<void>(::CloseHandle(section));
        return true;
    }

    /// True when this process can open the mutex `name` with every right.
    bool opensMutexWithFullAccess(const std::string& name)
    {
        HANDLE const mutex = ::OpenMutexA(MUTEX_ALL_ACCESS, FALSE, name.c_str());
        if (mutex == nullptr)
        {
            return false;
        }
        static_cast<void>(::CloseHandle(mutex));
        return true;
    }

    /// True when this process can create a section in the Global namespace, which needs SeCreateGlobalPrivilege
    /// outside session 0.
    bool createsGlobalSections(const std::string& probeName)
    {
        HANDLE const section = ::CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0U, 4096U,
                                                    ("Global\\" + probeName).c_str());
        if (section == nullptr)
        {
            return false;
        }
        static_cast<void>(::CloseHandle(section));
        return true;
    }
} // namespace

TEST(SharedHeapOptions, RestrictiveSecurityDescriptorStillLetsOpenersIn)
{
    PeerSetup setup{"restrictive_sddl"};
    mpcabi::heap::HeapOptions options{};
    // The owner of every object, this account, may use them and nothing more: no READ_CONTROL, WRITE_DAC or DELETE.
    std::string descriptor{"D:P(A;;GRGWGX;;;OW)"};
    options.access.windowsSecurityDescriptor = descriptor.c_str();
    mpcabi::heap::SharedHeap heap = setup.createHeap(options);
    // The heap applies its own copy to segment 1, added once the caller's string no longer holds a descriptor.
    descriptor.assign(descriptor.size(), 'x');
    int* const inSegment0 = allocateFill(heap, 1);
    int* const inSegment1 = allocateFill(heap, 77);
    setup.publish(0U, inSegment1);
    // The descriptor reached the control object, both segments, the later one included, and the lock.
    const std::string prefix = "Local\\" + setup.name;
    for (const char* const suffix : {".heap.control", ".heap.segment.0", ".heap.segment.1"})
    {
        EXPECT_FALSE(opensSectionWithFullAccess(prefix + suffix));
    }
    EXPECT_FALSE(opensMutexWithFullAccess(prefix + ".heap.control.mx0"));
    // The peer asks only for what an opener uses.
    mpcabi::test::ChildProcess peer = setup.start("use-heap");
    requireExitCode(peer, EXIT_SUCCESS, "opener");
    EXPECT_EQ(*inSegment1, 77 + mpcabi::test::HeapPeerWriteBackOffset);
    heap.free(inSegment1);
    heap.free(inSegment0);
}

TEST(SharedHeapOptions, GlobalNamespaceIsUsedForEveryObject)
{
    PeerSetup setup{"global_namespace"};
    mpcabi::heap::HeapOptions options{};
    options.access.objectNamespace = mpcabi::os::ObjectNamespace::Global;
    if (!createsGlobalSections(setup.name + ".probe"))
    {
        std::printf("no SeCreateGlobalPrivilege: creating a Global heap must fail\n");
        bool refused = false;
        try
        {
            const mpcabi::heap::SharedHeap heap = setup.createHeap(options);
        }
        catch (const mpcabi::heap::HeapError& error)
        {
            refused =
                (error.code() == mpcabi::detail::LastErrorCode::OsError) &&
                (std::strstr(error.what(), ("Global\\" + setup.name + ".heap.control").c_str()) != nullptr) &&
                (std::strstr(error.what(), "creating a Global\\ section needs SeCreateGlobalPrivilege") != nullptr);
        }
        EXPECT_TRUE(refused);
        return;
    }
    mpcabi::heap::SharedHeap heap = setup.createHeap(options);
    int* const inSegment0 = allocateFill(heap, 1);
    int* const inSegment1 = allocateFill(heap, 88);
    setup.publish(0U, inSegment1);
    // The peer finds no heap under Local, then opens the control object, the segments and the lock under Global.
    mpcabi::test::ChildProcess peer = setup.start("use-global-heap");
    requireExitCode(peer, EXIT_SUCCESS, "Global opener");
    EXPECT_EQ(*inSegment1, 88 + mpcabi::test::HeapPeerWriteBackOffset);
    heap.free(inSegment1);
    heap.free(inSegment0);
}
#endif

#if defined(MPCABI_LINUX_FAULT_BACKEND_USERFAULTFD)
namespace
{
    /// Runs the peer in `mode`, which refuses itself the fault backend and then tries to create a heap, and requires
    /// that it exits successfully and created nothing.
    void requireRefusedCreation(const char* const mode, const char* const suffix)
    {
        const std::string name = heapName(suffix);
        const mpcabi::test::HeapPeerLink link{name + ".peer", mpcabi::thread::WaitWordSide::Creator};
        mpcabi::test::ChildProcess peer{gHeapPeerExecutable, {mode, link.name, name}};
        requireExitCode(peer, EXIT_SUCCESS, mode);
        EXPECT_TRUE(sharedObjectIsGone(name + ".heap.control"));
        EXPECT_TRUE(sharedObjectIsGone(name + ".heap.segment.0"));
    }
} // namespace

TEST(MultiprocessSharedHeap, UserfaultfdBlockedBySeccompFailsCleanly)
{
    // A seccomp filter refuses userfaultfd(2) to the peer, as a container policy can: the plain call and the
    // user-mode-only retry both fail, and so does every heap creation, naming userfaultfd.
    requireRefusedCreation("seccomp", "seccomp");
}

TEST(MultiprocessSharedHeap, MlockallFutureFailsCleanly)
{
    if (sanitizerBuild())
    {
        GTEST_SKIP() << "the sanitizer runtime turns mlockall into a no-op";
    }
    // Under mlockall(MCL_FUTURE) every new mapping is populated at once, so a userfaultfd window would never fault:
    // heap creation fails before reserving it, naming mlockall(MCL_FUTURE).
    requireRefusedCreation("mlockall", "mlockall");
}
#endif

TEST(SharedHeapCreation, OpenWaitsForAnOwnerStillCreating)
{
    PeerSetup setup{"open_waits"};
    mpcabi::test::ChildProcess peer = startPausedCreation(setup, "create-paused");
    // A second owner cannot create the heap meanwhile.
    const std::pair<Code, std::string> second = createResult(setup);
    EXPECT_TRUE(second.first == Code::OsError);
#if defined(_WIN32)
    EXPECT_TRUE(mentions(second.second, "another process is creating"));
    // The opener finds the control block incomplete and waits on the owner's initialization gate.
    std::future<std::pair<Code, std::string>> opened =
        std::async(std::launch::async, [&setup]() { return openResult(setup.name, StepTimeout); });
    // An opener that does not wait would have returned by now.
    EXPECT_TRUE(opened.wait_for(std::chrono::milliseconds{200}) == std::future_status::timeout);
    finishPausedCreation(setup, peer);
    EXPECT_TRUE(opened.get().first == Code::None);
#else
    EXPECT_TRUE(mentions(second.second, setup.name + ".heap.segment.0"));
    // The control object appears only once the heap is complete: until then the heap does not exist.
    const std::pair<Code, std::string> missing = openResult(setup.name, StepTimeout);
    EXPECT_TRUE((missing.first == Code::OsError) && mentions(missing.second, "(errno " + std::to_string(ENOENT) + ")"));
    finishPausedCreation(setup, peer);
    EXPECT_TRUE(openResult(setup.name, StepTimeout).first == Code::None);
#endif
    endPausedCreation(setup, peer);
}

TEST(SharedHeapCreation, OwnerDyingDuringCreationIsReported)
{
    PeerSetup setup{"owner_dies_creating"};
    mpcabi::test::ChildProcess peer = startPausedCreation(setup, "create-paused");
    const std::string segment0 = setup.name + ".heap.segment.0";
#if defined(_WIN32)
    const std::string control = setup.name + ".heap.control";
    const std::string gateName = "Local\\" + control + ".ig0";
    {
        // This process holds the control object and the gate, as openers that found the heap incomplete do.
        const mpcabi::os::SharedMemory controlObject = mpcabi::os::SharedMemory::openExisting(control);
        HANDLE const gate = ::OpenMutexA(SYNCHRONIZE, FALSE, gateName.c_str());
        peer.kill();
        const bool exited = peer.waitForExit(ExitTimeout).exited;
        // The owner died holding the gate, so an opener acquires it abandoned, without waiting for openTimeout.
        const std::pair<Code, std::string> abandoned = openResult(setup.name, StepTimeout);
        static_cast<void>(::CloseHandle(gate));
        EXPECT_TRUE((gate != nullptr) && exited);
        EXPECT_TRUE(abandoned.first == Code::Abandoned);
        // Without the gate, an opener learns the same.
        EXPECT_TRUE(openResult(setup.name, StepTimeout).first == Code::Abandoned);
        EXPECT_EQ(cOpenStatus(setup.name, 20000U), mpcabi_status_abandoned);
    }
    // Nothing is left once this process closed the control object.
    EXPECT_TRUE(sharedObjectIsGone(control));
    EXPECT_TRUE(sharedObjectIsGone(segment0));
    HANDLE const leftGate = ::OpenMutexA(SYNCHRONIZE, FALSE, gateName.c_str());
    EXPECT_TRUE(leftGate == nullptr);
#else
    peer.kill();
    EXPECT_TRUE(peer.waitForExit(ExitTimeout).exited);
    // The control object was never published, so the heap does not exist. Segment 0 was, and stays until it is
    // removed.
    const std::pair<Code, std::string> missing = openResult(setup.name, StepTimeout);
    EXPECT_TRUE((missing.first == Code::OsError) && mentions(missing.second, "(errno " + std::to_string(ENOENT) + ")"));
    EXPECT_FALSE(sharedObjectIsGone(segment0));
    // A new owner fails on it and says how to remove it; once removed, the heap can be created.
    const std::pair<Code, std::string> taken = createResult(setup);
    EXPECT_TRUE((taken.first == Code::OsError) && mentions(taken.second, "remove /dev/shm/" + setup.name + ".heap.*"));
    EXPECT_TRUE(mpcabi::os::unlinkSharedMemory(segment0.c_str()));
    EXPECT_TRUE(createResult(setup).first == Code::None);
#endif
}

#if defined(_WIN32)
TEST(SharedHeapCreation, OpenTimesOut)
{
    PeerSetup setup{"open_times_out"};
    mpcabi::test::ChildProcess peer = startPausedCreation(setup, "create-paused");
    const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    const std::pair<Code, std::string> result = openResult(setup.name, std::chrono::milliseconds{100});
    const std::chrono::steady_clock::duration waited = std::chrono::steady_clock::now() - started;
    EXPECT_TRUE((result.first == Code::Timeout) && mentions(result.second, "HeapOptions::openTimeout"));
    EXPECT_TRUE(waited >= std::chrono::milliseconds{50});
    // The C API takes the wait from open_timeout_ms, which the message names too.
    const std::chrono::steady_clock::time_point cStarted = std::chrono::steady_clock::now();
    EXPECT_EQ(cOpenStatus(setup.name, 100U), mpcabi_status_timeout);
    EXPECT_TRUE(std::chrono::steady_clock::now() - cStarted >= std::chrono::milliseconds{50});
    EXPECT_TRUE(mentions(mpcabi_last_error_message(), "mpcabi_heap_options.open_timeout_ms"));
    finishPausedCreation(setup, peer);
    endPausedCreation(setup, peer);
}
#else
TEST(SharedHeapCreation, LinuxFallbackReportsAHeapStillBeingCreated)
{
    // Both processes create as on a system without O_TMPFILE or /proc: the peer's control object exists while it
    // builds the heap, and this process opens by the rule for that case.
    const NonAtomicPublication forced{};
    PeerSetup setup{"fallback_still_creating"};
    mpcabi::test::ChildProcess peer = startPausedCreation(setup, "create-paused-non-atomic");
    const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    const std::pair<Code, std::string> creating = openResult(setup.name, StepTimeout);
    // At once: openTimeout plays no part.
    EXPECT_TRUE(std::chrono::steady_clock::now() - started < StepTimeout / 2);
    EXPECT_TRUE((creating.first == Code::Timeout) && mentions(creating.second, "is still being created"));
    EXPECT_EQ(cOpenStatus(setup.name, 20000U), mpcabi_status_timeout);
    finishPausedCreation(setup, peer);
    EXPECT_TRUE(openResult(setup.name, StepTimeout).first == Code::None);
    endPausedCreation(setup, peer);
}
#endif

namespace
{
    /// What the opens of heap `name` report while its owner fails to create it.
    struct FailedCreationOpens final
    {
        std::string name;
        std::pair<Code, std::string> cpp;
        mpcabi_status c;
        std::string cMessage;
    };

    /// The creation failure hook of OpenReportsAHeapItsOwnerFailedToCreate: opens the heap with both APIs.
    void openFailingHeap(void* const context)
    {
        auto& opens = *static_cast<FailedCreationOpens*>(context);
        opens.cpp = openResult(opens.name, StepTimeout);
        opens.c = cOpenStatus(opens.name, 20000U);
        opens.cMessage = mpcabi_last_error_message();
    }
} // namespace

TEST(SharedHeapCreation, OpenReportsAHeapItsOwnerFailedToCreate)
{
#if !defined(_WIN32)
    // As on a system without O_TMPFILE or /proc, so the control object of the failing heap exists by name.
    const NonAtomicPublication forced{};
#endif
    FailedCreationOpens opens{heapName("owner_failed"), {Code::None, std::string{}}, mpcabi_status_ok, std::string{}};
    mpcabi::heap::detail::HeapTestAccess::setCreationFailureForTest(&openFailingHeap, &opens);
    const std::pair<Code, std::string> created = heapErrorOf(
        [&opens]() { const mpcabi::heap::ServerHeap owner{opens.name, ReservedBytes, SegmentBytes, MaxSegments}; });
    mpcabi::heap::detail::HeapTestAccess::setCreationFailureForTest(nullptr, nullptr);
    EXPECT_TRUE(created.first == Code::RuntimeError);
    EXPECT_TRUE((opens.cpp.first == Code::RuntimeError) && mentions(opens.cpp.second, "its owner failed to create it"));
    EXPECT_EQ(opens.c, mpcabi_status_runtime_error);
    EXPECT_TRUE(opens.cMessage == opens.cpp.second);
    EXPECT_TRUE(sharedObjectIsGone(opens.name + ".heap.control"));
    EXPECT_TRUE(sharedObjectIsGone(opens.name + ".heap.segment.0"));
}

TEST(MultiprocessFaultCrash, RejectsFaultOutsideRegisteredHeap)
{
    PeerSetup setup{"fault_outside"};
    const mpcabi::heap::SharedHeap heap = setup.createHeap();
    // With the heap open, the peer reads an address outside every heap window: its backend passes the fault on.
    mpcabi::test::ChildProcess peer = setup.start("touch-outside");
    requireAccessViolation(setup, peer, "peer touching outside its heaps");
}

TEST(MultiprocessFaultCrash, UncommittedAccessInsideTheWindowKillsTheProcess)
{
    PeerSetup setup{"uncommitted_access"};
    mpcabi::heap::SharedHeap heap = setup.createHeap();
    // Segment 2 lies inside the window, and the owner has not created it.
    setup.link.block->addresses[0] = static_cast<std::uint64_t>(
        mpcabi::detail::addressFromPointer(heap.fixedBaseAddress()) + (2U * SegmentBytes) + 64U);
    mpcabi::test::ChildProcess peer = setup.start("touch-uncommitted");
    // The access itself faults on every backend; userfaultfd no longer aborts the process from its service thread.
    requireAccessViolation(setup, peer, "peer touching an uncommitted segment");
    EXPECT_EQ(heap.segmentCount(), 1U);
    void* const block = heap.malloc(64U);
    EXPECT_TRUE(block != nullptr);
    heap.free(block);
    EXPECT_TRUE(heap.checkInvariants());
}

#if defined(MPCABI_LINUX_FAULT_BACKEND_SIGNAL)
TEST(MultiprocessFaultCrash, UserSentSigsegvStillTerminates)
{
    PeerSetup setup{"user_sent_sigsegv"};
    mpcabi::heap::SharedHeap heap = setup.createHeap();
    auto* const value = static_cast<int*>(heap.malloc(sizeof(int)));
    *value = 5;
    setup.publish(0U, value);
    // The peer sends itself a SIGSEGV whose siginfo bytes name its unmapped segment 0: not a fault, so it dies.
    mpcabi::test::ChildProcess peer = setup.start("send-sigsegv");
    requireAccessViolation(setup, peer, "peer sending itself SIGSEGV");
    heap.free(value);
}
#endif

int mpcabi::test::prepare(int argc, char** argv)
{
    const bool crash = (argc == 4) && (std::strcmp(argv[3], "crash") == 0);
    if ((argc != 3) && (!crash))
    {
        std::fprintf(stderr, "usage: mpcabi_heap_multiprocess_tests <heap peer> <sync child> [crash]\n");
        return EXIT_FAILURE;
    }
    gHeapPeerExecutable = argv[1];
    gSyncChildExecutable = argv[2];
    if (crash && sanitizerBuild())
    {
        std::printf("%s skipped: in a sanitizer build the sanitizer catches the SIGSEGV that its peers die of\n",
                    CrashSuite);
        return SkipExitCode;
    }
    const int gate = faultBackendGate();
    if (gate != 0)
    {
        return gate;
    }
    GTEST_FLAG_SET(filter, std::string{crash ? "" : "-"} + CrashSuite + ".*");
    return RunTests;
}
