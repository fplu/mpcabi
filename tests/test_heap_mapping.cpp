// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The heap registry as the only mapper of heap segments: probes, lazy mapping through the fault backend, slot reuse,
// the registry limit and the validation of the shared geometry and segment records.

#include "support/heap_addresses.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <mpcabi/c_api.h>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/heap/detail/fault_registry.hpp>
#include <mpcabi/heap/detail/shared_structs.hpp>
#include <mpcabi/heap/detail/testing.hpp>
#include <mpcabi/heap/error.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <mpcabi/heap/limits.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/os/virtual_memory.hpp>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <sys/mman.h>
#endif

namespace
{
    using mpcabi::heap::detail::FaultAddressResolution;
    using mpcabi::heap::detail::HeapTestAccess;
    using mpcabi::heap::detail::probeFaultAddress;
    using mpcabi::heap::detail::registeredFaultMappedHeapCount;

    /// Segment size of the heaps that grow, one allocation of SegmentFillBytes per segment.
    constexpr std::size_t SegmentBytes = 16384U;

    /// More than half the payload of a segment, so each allocation of this size starts a new segment.
    constexpr std::size_t SegmentFillBytes = 10000U;

    /// Returns a heap name that is stable for one test process.
    std::string heapName(const std::string& suffix)
    {
        static const std::string testRunId = std::to_string(
            static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
            1000000000ULL);
        return "mpcabi.test.heap.mapping." + suffix + "." + testRunId;
    }

    const void* byteAt(const void* const base, const std::size_t offset) noexcept
    {
        return static_cast<const unsigned char*>(base) + offset;
    }

    /// Reads through a volatile pointer, so the access happens here and faults here.
    int readValue(const int* const value) noexcept
    {
        return *static_cast<const volatile int*>(value);
    }

    /// True when [address, address + bytes) holds a mapping or reservation of this process, so nothing else can be
    /// placed there.
    bool rangeIsTaken(const void* const address, const std::size_t bytes) noexcept
    {
#if defined(_WIN32)
        static_cast<void>(bytes);
        MEMORY_BASIC_INFORMATION information{};
        return (::VirtualQuery(address, &information, sizeof(information)) != 0U) && (information.State != MEM_FREE);
#elif defined(MAP_FIXED_NOREPLACE)
        void* const probe = ::mmap(const_cast<void*>(address), bytes, PROT_NONE,
                                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (probe == MAP_FAILED)
        {
            return errno == EEXIST;
        }
        // A kernel without MAP_FIXED_NOREPLACE may have placed the probe elsewhere; it never replaces a mapping.
        static_cast<void>(::munmap(probe, bytes));
        return probe != address;
#else
        static_cast<void>(address);
        static_cast<void>(bytes);
        return true;
#endif
    }

    /// HeapTestAccess::Pause that runs the std::function<void()> its context points to.
    void runChange(void* const context)
    {
        (*static_cast<std::function<void()>*>(context))();
    }

    /// True when a ClientHeap of `name` at `expectedBase`, opened in the process that owns the heap, passes its checks
    /// and then fails to reserve the window because the owner's own window holds the base.
    bool openFindsTheOwnersWindow(const std::string& name, void* const expectedBase = nullptr)
    {
        try
        {
            const mpcabi::heap::ClientHeap client{name, mpcabi::test::atBase(expectedBase)};
        }
        catch (const mpcabi::heap::HeapError& error)
        {
            return mpcabi::test::isWindowConflict(error);
        }
        return false;
    }

    /// An owned heap with room for `maxSegments` segments, grown to `segments`. values[i] is the first allocation in
    /// segment i and holds 1000 + i.
    struct GrownHeap final
    {
        GrownHeap(const std::string& name, const std::size_t segments, const std::size_t maxSegments)
            : owner{name, maxSegments * SegmentBytes, SegmentBytes, maxSegments}, values{}
        {
            for (std::size_t index = 0U; index < segments; ++index)
            {
                auto* const value = static_cast<int*>(owner.malloc(SegmentFillBytes));
                *value = 1000 + static_cast<int>(index);
                values.push_back(value);
            }
        }

        mpcabi::heap::SharedHeap& heap() noexcept
        {
            return owner.heap();
        }

        /// Start of segment `index`.
        const void* segment(const std::size_t index) noexcept
        {
            return byteAt(heap().fixedBaseAddress(), index * SegmentBytes);
        }

        mpcabi::heap::ServerHeap owner;
        std::vector<int*> values;
    };
} // namespace

TEST(SharedHeap, FaultResolverHandlesMultipleFixedHeaps)
{
    constexpr std::size_t bytes = 16384U;
    const mpcabi::heap::ServerHeap first{heapName("fault_multi_0"), bytes, 8192U, 2U};
    const mpcabi::heap::ServerHeap second{heapName("fault_multi_1"), bytes, 8192U, 2U};
    const void* const firstBase = first.heap().fixedBaseAddress();
    const void* const secondBase = second.heap().fixedBaseAddress();

    EXPECT_TRUE(registeredFaultMappedHeapCount() >= 2U);
    EXPECT_TRUE(probeFaultAddress(byteAt(firstBase, 64U)) == FaultAddressResolution::AlreadyMapped);
    EXPECT_TRUE(probeFaultAddress(byteAt(secondBase, 64U)) == FaultAddressResolution::AlreadyMapped);
    EXPECT_TRUE(probeFaultAddress(byteAt(secondBase, 9000U)) == FaultAddressResolution::NotCommitted);
    EXPECT_TRUE(probeFaultAddress(mpcabi::detail::pointerFromAddress<void>(static_cast<std::uintptr_t>(0x12345U))) ==
                FaultAddressResolution::NotInRegisteredHeap);
}

TEST(SharedHeap, FaultResolverTreatsCommittedRangeAsSeveralPages)
{
    constexpr std::size_t reservedBytes = 32768U;
    constexpr std::size_t segmentBytes = 16384U;
    const mpcabi::heap::ServerHeap owned{heapName("fault_pages"), reservedBytes, segmentBytes, 2U};
    const void* const base = owned.heap().fixedBaseAddress();

    EXPECT_TRUE(probeFaultAddress(byteAt(base, 128U)) == FaultAddressResolution::AlreadyMapped);
    EXPECT_TRUE(probeFaultAddress(byteAt(base, 8192U + 128U)) == FaultAddressResolution::AlreadyMapped);
    EXPECT_TRUE(probeFaultAddress(byteAt(base, segmentBytes + 128U)) == FaultAddressResolution::NotCommitted);
}

TEST(SharedHeap, FaultRegistryProbeIsConcurrent)
{
    const mpcabi::heap::ServerHeap owned{heapName("fault_concurrent_probe"), 16384U, 8192U, 2U};
    const void* const address = byteAt(owned.heap().fixedBaseAddress(), 128U);
    std::atomic<int> successfulProbes{0};
    auto probeFunction = [address, &successfulProbes]()
    {
        for (std::size_t index = 0U; index < 64U; ++index)
        {
            if (probeFaultAddress(address) == FaultAddressResolution::AlreadyMapped)
            {
                successfulProbes.fetch_add(1, std::memory_order_acq_rel);
            }
        }
    };
    std::thread thread0{probeFunction};
    std::thread thread1{probeFunction};
    std::thread thread2{probeFunction};
    thread0.join();
    thread1.join();
    thread2.join();
    EXPECT_EQ(successfulProbes.load(std::memory_order_acquire), 192);
}

TEST(SharedHeap, FaultMappedHeapRegistrationFailureThrows)
{
    constexpr std::size_t bytes = 8192U;
    const std::size_t initialCount = registeredFaultMappedHeapCount();
    const std::size_t heapsToCreate =
        (initialCount < mpcabi::heap::MaxFaultMappedHeaps) ? (mpcabi::heap::MaxFaultMappedHeaps - initialCount) : 0U;
    std::vector<std::unique_ptr<mpcabi::heap::ServerHeap>> heaps{};
    heaps.reserve(heapsToCreate);
    for (std::size_t index = 0U; index < heapsToCreate; ++index)
    {
        heaps.push_back(std::make_unique<mpcabi::heap::ServerHeap>(heapName("registry_full_" + std::to_string(index)),
                                                                   bytes, bytes, 1U));
    }

    bool exhausted = false;
    try
    {
        const mpcabi::heap::ServerHeap extra{heapName("registry_full_extra"), bytes, bytes, 1U};
    }
    catch (const mpcabi::heap::HeapError& error)
    {
        exhausted = (error.code() == mpcabi::detail::LastErrorCode::Exhausted) &&
                    (std::strstr(error.what(), "MPCABI_MAX_FAULT_MAPPED_HEAPS") != nullptr);
    }
    EXPECT_TRUE(exhausted);

    EXPECT_EQ(mpcabi_heap_max_open_heaps(), mpcabi::heap::MaxFaultMappedHeaps);
    mpcabi_heap_handle* handle = nullptr;
    EXPECT_EQ(mpcabi_heap_create(heapName("registry_full_extra_c").c_str(), bytes, bytes, 1U, nullptr, &handle),
              mpcabi_status_exhausted);
    EXPECT_TRUE(handle == nullptr);

    // An open fails alike once it reserved its window, at a base the heap publishes for it: in this process the heap's
    // own window holds its base.
    EXPECT_FALSE(heaps.empty());
    mpcabi::heap::SharedHeap& opened = heaps.front()->heap();
    mpcabi::heap::detail::HeapControlBlock& control = HeapTestAccess::control(opened);
    const std::uint64_t ownBase = control.fixedBaseAddress;
    void* const published = mpcabi::test::freeHighBase(bytes);
    EXPECT_TRUE(published != nullptr);
    control.fixedBaseAddress = static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(published));
    const mpcabi_status opening = mpcabi_heap_open(opened.name(), nullptr, &handle);
    control.fixedBaseAddress = ownBase;
    EXPECT_EQ(opening, mpcabi_status_exhausted);
    EXPECT_TRUE(handle == nullptr);
}

TEST(SharedHeapMapping, GuardInstallsWithoutRegisteredHeaps)
{
    EXPECT_EQ(registeredFaultMappedHeapCount(), 0U);
    const mpcabi::heap::FaultMappingGuard guard{};
    EXPECT_TRUE(guard.installed());
    EXPECT_TRUE(HeapTestAccess::faultBackendMode() != mpcabi::heap::detail::FaultBackendMode::NotRunning);
}

TEST(SharedHeapMapping, TwoHeapsInOneProcessBothServeFaults)
{
    GrownHeap first{heapName("two_heaps_0"), 2U, 2U};
    GrownHeap second{heapName("two_heaps_1"), 2U, 2U};
    EXPECT_TRUE(HeapTestAccess::forgetSegmentMapping(first.heap(), 1U));
    EXPECT_TRUE(HeapTestAccess::forgetSegmentMapping(second.heap(), 1U));
    EXPECT_TRUE(probeFaultAddress(first.values[1]) == FaultAddressResolution::NotMapped);
    EXPECT_TRUE(probeFaultAddress(second.values[1]) == FaultAddressResolution::NotMapped);

    EXPECT_EQ(readValue(first.values[1]), 1001);
    EXPECT_EQ(readValue(second.values[1]), 1001);
    EXPECT_TRUE(probeFaultAddress(first.values[1]) == FaultAddressResolution::AlreadyMapped);
    EXPECT_TRUE(probeFaultAddress(second.values[1]) == FaultAddressResolution::AlreadyMapped);
}

TEST(SharedHeapMapping, ForgottenSegmentsAreMappedOnTouchInAnyOrder)
{
    GrownHeap grown{heapName("any_order"), 4U, 4U};
    EXPECT_EQ(grown.heap().segmentCount(), 4U);
    for (std::size_t index = 1U; index < 4U; ++index)
    {
        EXPECT_TRUE(HeapTestAccess::forgetSegmentMapping(grown.heap(), index));
    }
    for (const std::size_t index : {3U, 1U, 2U})
    {
        EXPECT_TRUE(probeFaultAddress(grown.values[index]) == FaultAddressResolution::NotMapped);
        EXPECT_EQ(readValue(grown.values[index]), 1000 + static_cast<int>(index));
        EXPECT_TRUE(probeFaultAddress(grown.values[index]) == FaultAddressResolution::AlreadyMapped);
    }
    EXPECT_TRUE(grown.heap().checkInvariants());
}

TEST(SharedHeapMapping, ConcurrentFirstTouchMapsOnce)
{
    constexpr std::size_t threadCount = 4U;
    GrownHeap grown{heapName("concurrent_touch"), 2U, 2U};
    EXPECT_TRUE(HeapTestAccess::forgetSegmentMapping(grown.heap(), 1U));
    const int* const value = grown.values[1];

    std::atomic<bool> start{false};
    std::atomic<std::size_t> waiting{0U};
    std::array<int, threadCount> seen{};
    std::vector<std::thread> threads{};
    threads.reserve(threadCount);
    for (std::size_t index = 0U; index < threadCount; ++index)
    {
        threads.emplace_back(
            [&, index]()
            {
                waiting.fetch_add(1U, std::memory_order_acq_rel);
                while (!start.load(std::memory_order_acquire))
                {
                    std::this_thread::yield();
                }
                seen[index] = readValue(value);
            });
    }
    // All threads touch the unmapped segment together, so several of them fault on it before it is mapped.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
    while ((waiting.load(std::memory_order_acquire) < threadCount) && (std::chrono::steady_clock::now() < deadline))
    {
        std::this_thread::yield();
    }
    start.store(true, std::memory_order_release);
    for (std::thread& thread : threads)
    {
        thread.join();
    }
    for (const int observed : seen)
    {
        EXPECT_EQ(observed, 1001);
    }
    EXPECT_TRUE(probeFaultAddress(value) == FaultAddressResolution::AlreadyMapped);
    // A second mapper would have failed on Windows (no placeholder left) or left two owners of the range on Linux.
    EXPECT_TRUE(grown.heap().refresh());
    EXPECT_TRUE(grown.heap().checkInvariants());
}

TEST(SharedHeapMapping, RefreshAndMallocAfterALazyMappingKeepOneMapping)
{
    GrownHeap grown{heapName("refresh_after_lazy"), 2U, 2U};
    EXPECT_TRUE(HeapTestAccess::forgetSegmentMapping(grown.heap(), 1U));
    EXPECT_EQ(readValue(grown.values[1]), 1001);

    // The fault path mapped segment 1; refresh and malloc find that mapping instead of mapping the segment again.
    EXPECT_TRUE(grown.heap().refresh());
    void* const extra = grown.owner.malloc(64U);
    EXPECT_TRUE(extra != nullptr);
    EXPECT_EQ(readValue(grown.values[1]), 1001);
    EXPECT_TRUE(probeFaultAddress(grown.values[1]) == FaultAddressResolution::AlreadyMapped);
    grown.owner.free(extra);
    EXPECT_TRUE(grown.heap().checkInvariants());
}

TEST(SharedHeapMapping, FreeInALazilyMappedSegment)
{
    GrownHeap grown{heapName("free_lazy"), 2U, 2U};
    EXPECT_TRUE(HeapTestAccess::forgetSegmentMapping(grown.heap(), 1U));
    EXPECT_TRUE(probeFaultAddress(grown.values[1]) == FaultAddressResolution::NotMapped);

    mpcabi::detail::clearLastError();
    grown.owner.free(grown.values[1]);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::None);
    EXPECT_TRUE(probeFaultAddress(grown.values[1]) == FaultAddressResolution::AlreadyMapped);
    EXPECT_TRUE(grown.heap().checkInvariants());
    // The block was freed: segment 1 holds it again, and segment 0 has no room for it.
    void* const again = grown.owner.malloc(SegmentFillBytes);
    EXPECT_TRUE(again == grown.values[1]);
    EXPECT_EQ(grown.heap().segmentCount(), 2U);
}

TEST(SharedHeapMapping, ContainsSeesCommittedSegmentsNotMappedHere)
{
    GrownHeap grown{heapName("contains_lazy"), 2U, 3U};
    EXPECT_TRUE(HeapTestAccess::forgetSegmentMapping(grown.heap(), 1U));

    EXPECT_TRUE(grown.heap().contains(grown.values[1]));
    EXPECT_TRUE(grown.heap().contains(byteAt(grown.segment(1U), SegmentBytes - 1U)));
    // contains maps nothing.
    EXPECT_TRUE(probeFaultAddress(grown.values[1]) == FaultAddressResolution::NotMapped);
    EXPECT_FALSE(grown.heap().contains(byteAt(grown.segment(2U), 64U)));
    const int local = 0;
    EXPECT_FALSE(grown.heap().contains(&local));
    EXPECT_FALSE(grown.heap().contains(nullptr));
}

#if !defined(_WIN32)
TEST(SharedHeapMapping, ForgottenRangeStaysReserved)
{
    GrownHeap grown{heapName("forgotten_reserved"), 2U, 2U};
    EXPECT_TRUE(HeapTestAccess::forgetSegmentMapping(grown.heap(), 1U));

    // The view went back to a reservation of the window: no other mapping can be placed there.
    EXPECT_TRUE(rangeIsTaken(grown.segment(1U), SegmentBytes));
    EXPECT_TRUE(probeFaultAddress(grown.values[1]) == FaultAddressResolution::NotMapped);
    EXPECT_EQ(readValue(grown.values[1]), 1001);
}
#endif

TEST(SharedHeapMapping, HeapCanBeCreatedAgainAtTheSameBase)
{
    constexpr std::size_t reservedBytes = 4U * SegmentBytes;
    // Not a window the system handed out and took back: its next mappings, such as a fault backend's thread, go there.
    void* const base = mpcabi::test::freeHighBase(reservedBytes);
    EXPECT_TRUE(base != nullptr);
    for (std::size_t round = 0U; round < 2U; ++round)
    {
        // Every round fails unless the previous heap gave back every placeholder or reservation of its window.
        mpcabi::heap::SharedHeap heap = mpcabi::test::ownedHeap(heapName("same_base_" + std::to_string(round)),
                                                                reservedBytes, SegmentBytes, 4U, base);
        EXPECT_TRUE(heap.fixedBaseAddress() == base);
        void* const first = heap.malloc(SegmentFillBytes);
        void* const second = heap.malloc(SegmentFillBytes);
        EXPECT_EQ(heap.segmentCount(), 2U);
        heap.free(first);
        heap.free(second);
    }
}

TEST(SharedHeapMapping, CorruptSegmentRecordIsNotMapped)
{
    GrownHeap grown{heapName("corrupt_record"), 2U, 2U};
    EXPECT_TRUE(HeapTestAccess::forgetSegmentMapping(grown.heap(), 1U));
    mpcabi::heap::detail::SegmentRecord& record = HeapTestAccess::control(grown.heap()).segments[1];

    const auto expectRejected = [&grown]()
    {
        mpcabi::detail::clearLastError();
        EXPECT_FALSE(grown.heap().refresh());
        EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::ProtocolMismatch);
        EXPECT_TRUE(probeFaultAddress(grown.values[1]) == FaultAddressResolution::Corrupt);
        EXPECT_TRUE(rangeIsTaken(grown.segment(1U), SegmentBytes));
    };
    const std::uint64_t bytes = record.bytes;
    record.bytes = bytes * 2U;
    expectRejected();
    record.bytes = bytes;
    const std::uint32_t index = record.index;
    record.index = index + 1U;
    expectRejected();
    record.index = index;
    const std::uint32_t objectId = record.objectId;
    record.objectId = objectId + 1U;
    expectRejected();
    record.objectId = objectId;

    // Nothing was mapped while the record was wrong.
    EXPECT_TRUE(probeFaultAddress(grown.values[1]) == FaultAddressResolution::NotMapped);
    EXPECT_TRUE(grown.heap().refresh());
    EXPECT_EQ(readValue(grown.values[1]), 1001);
}

TEST(SharedHeapMapping, SegmentCountBeyondTheSnapshotIsRejected)
{
    GrownHeap grown{heapName("count_beyond"), 2U, 2U};
    std::atomic<std::uint32_t>& segmentCount = HeapTestAccess::control(grown.heap()).segmentCount;
    const std::uint32_t count = segmentCount.load(std::memory_order_acquire);
    segmentCount.store(3U, std::memory_order_release);

    // refresh and checkInvariants hold no lock: they report the count and leave the heap as it is.
    mpcabi::detail::clearLastError();
    EXPECT_FALSE(grown.heap().refresh());
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::ProtocolMismatch);
    EXPECT_FALSE(grown.heap().checkInvariants());

    // malloc holds the heap lock, so it retires the heap for every process.
    mpcabi::detail::clearLastError();
    const bool rejected = (grown.owner.malloc(64U) == nullptr) &&
                          (mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::ProtocolMismatch) &&
                          (std::strstr(mpcabi::detail::lastErrorMessage(), "segment count 3") != nullptr);
    segmentCount.store(count, std::memory_order_release);
    EXPECT_TRUE(rejected);
    // The heap stays retired once the count is right again.
    EXPECT_TRUE(grown.heap().checkInvariants());
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(grown.owner.malloc(64U) == nullptr);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::Abandoned);
    mpcabi::detail::clearLastError();
    grown.owner.free(grown.values[0]);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::Abandoned);

    // free holds the lock as well, and retires the heap the same way.
    GrownHeap freed{heapName("count_beyond_free"), 2U, 2U};
    std::atomic<std::uint32_t>& freedCount = HeapTestAccess::control(freed.heap()).segmentCount;
    freedCount.store(3U, std::memory_order_release);
    mpcabi::detail::clearLastError();
    freed.owner.free(freed.values[0]);
    const bool freeRejected = (mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::ProtocolMismatch) &&
                              (std::strstr(mpcabi::detail::lastErrorMessage(), "segment count 3") != nullptr);
    freedCount.store(count, std::memory_order_release);
    EXPECT_TRUE(freeRejected);
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(freed.owner.malloc(64U) == nullptr);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::Abandoned);
}

TEST(SharedHeapMapping, LoweredSegmentCountRetiresTheHeap)
{
    // A segment past the count means a peer lowered it. malloc and free find it under the heap
    // lock, though segment 0 has room, report ProtocolMismatch and retire the heap for every process.
    for (const bool byFree : {false, true})
    {
        GrownHeap grown{heapName(byFree ? "count_lowered_free" : "count_lowered_malloc"), 2U, 2U};
        std::atomic<std::uint32_t>& segmentCount = HeapTestAccess::control(grown.heap()).segmentCount;
        segmentCount.store(1U, std::memory_order_release);
        mpcabi::detail::clearLastError();
        if (byFree)
        {
            grown.owner.free(grown.values[0]);
        }
        const bool rejected =
            (byFree || (grown.owner.malloc(64U) == nullptr)) &&
            (mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::ProtocolMismatch) &&
            (std::strstr(mpcabi::detail::lastErrorMessage(), "segment count 1, but segment 1 exists") != nullptr);
        segmentCount.store(2U, std::memory_order_release);
        EXPECT_TRUE(rejected);
        mpcabi::detail::clearLastError();
        EXPECT_TRUE(grown.owner.malloc(64U) == nullptr);
        EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::Abandoned);
    }
}

TEST(SharedHeapMapping, SegmentCountStaysWithinTheCapacity)
{
    GrownHeap grown{heapName("count_raised"), 2U, 2U};
    std::atomic<std::uint32_t>& segmentCount = HeapTestAccess::control(grown.heap()).segmentCount;
    segmentCount.store(1000U, std::memory_order_release);
    const std::size_t reported = grown.heap().segmentCount();
    segmentCount.store(2U, std::memory_order_release);
    EXPECT_EQ(reported, grown.heap().segmentCapacity());
}

TEST(SharedHeapMapping, InvalidGeometryIsRejectedBeforeMapping)
{
    GrownHeap grown{heapName("invalid_geometry"), 2U, 2U};
    mpcabi::heap::detail::HeapControlBlock& control = HeapTestAccess::control(grown.heap());
    const std::string name = grown.heap().name();
    // The published geometry is valid: an open in this process passes the checks and fails on the owner's window.
    EXPECT_TRUE(openFindsTheOwnersWindow(name));

    const auto rejects = [&name](const char* const field)
    {
        try
        {
            const mpcabi::heap::ClientHeap client{name};
        }
        catch (const mpcabi::heap::HeapError& error)
        {
            return (error.code() == mpcabi::detail::LastErrorCode::ProtocolMismatch) &&
                   (std::strstr(error.what(), field) != nullptr);
        }
        return false;
    };
    const std::uint32_t maxSegments = control.maxSegments;
    control.maxSegments = static_cast<std::uint32_t>(mpcabi::heap::MaxHeapSegmentCount + 1U);
    EXPECT_TRUE(rejects("maxSegments"));
    control.maxSegments = maxSegments;

    const std::uint64_t segmentBytes = control.segmentBytes;
    control.segmentBytes = 1000U;
    EXPECT_TRUE(rejects("segmentBytes"));
    control.segmentBytes = segmentBytes;

    const std::uint64_t base = control.fixedBaseAddress;
    control.fixedBaseAddress = base + 8U;
    EXPECT_TRUE(rejects("fixedBaseAddress"));
    control.fixedBaseAddress = base;

    const std::uint64_t reservedBytes = control.reservedBytes;
    control.reservedBytes = reservedBytes + segmentBytes;
    EXPECT_TRUE(rejects("reservedBytes"));
    control.reservedBytes = reservedBytes;

    // The owner uses its own validated copy and never read the changed fields.
    void* const pointer = grown.owner.malloc(64U);
    EXPECT_TRUE(pointer != nullptr);
    grown.owner.free(pointer);
    EXPECT_TRUE(grown.heap().checkInvariants());
}

TEST(SharedHeapMapping, OpenRejectsInvalidGeometryBeforeReserving)
{
    GrownHeap grown{heapName("open_invalid_geometry"), 2U, 4U};
    mpcabi::heap::detail::HeapControlBlock& control = HeapTestAccess::control(grown.heap());
    const std::string name = grown.heap().name();
    const std::size_t registeredHeaps = registeredFaultMappedHeapCount();

    // In the owner's process a ClientHeap that got as far as reserving would find the owner's window at the base.
    // ProtocolMismatch instead shows that the geometry was refused first.
    enum class Outcome : std::uint8_t
    {
        Opened,
        ProtocolMismatch,
        AddressConflict,
        OtherError
    };
    const auto openClient = [&name](const char* const field)
    {
        try
        {
            const mpcabi::heap::ClientHeap client{name};
        }
        catch (const mpcabi::heap::HeapError& error)
        {
            if (mpcabi::test::isWindowConflict(error))
            {
                return Outcome::AddressConflict;
            }
            return ((error.code() == mpcabi::detail::LastErrorCode::ProtocolMismatch) &&
                    (std::strstr(error.what(), field) != nullptr))
                       ? Outcome::ProtocolMismatch
                       : Outcome::OtherError;
        }
        return Outcome::Opened;
    };
    EXPECT_TRUE(openClient("") == Outcome::AddressConflict);

    const std::uint32_t fixedAddressRequired = control.fixedAddressRequired;
    control.fixedAddressRequired = 0U;
    EXPECT_TRUE(openClient("fixedAddressRequired") == Outcome::ProtocolMismatch);
    control.fixedAddressRequired = fixedAddressRequired;

    const std::uint32_t maxSegments = control.maxSegments;
    control.maxSegments = 0U;
    EXPECT_TRUE(openClient("maxSegments") == Outcome::ProtocolMismatch);
    control.maxSegments = maxSegments;

    // Not a page multiple.
    const std::uint64_t segmentBytes = control.segmentBytes;
    control.segmentBytes = segmentBytes + 8U;
    EXPECT_TRUE(openClient("segmentBytes") == Outcome::ProtocolMismatch);
    control.segmentBytes = segmentBytes;

    const std::uint64_t base = control.fixedBaseAddress;
    control.fixedBaseAddress = 0U;
    EXPECT_TRUE(openClient("fixedBaseAddress") == Outcome::ProtocolMismatch);
    control.fixedBaseAddress = base;

    // More than maxSegments segments.
    const std::uint64_t reservedBytes = control.reservedBytes;
    control.reservedBytes = (static_cast<std::uint64_t>(maxSegments) + 1U) * segmentBytes;
    EXPECT_TRUE(openClient("reservedBytes") == Outcome::ProtocolMismatch);
    control.reservedBytes = reservedBytes;

    // The refused opens registered nothing, and the owner never read the changed fields.
    EXPECT_EQ(registeredFaultMappedHeapCount(), registeredHeaps);
    void* const pointer = grown.owner.malloc(64U);
    EXPECT_TRUE(pointer != nullptr);
    grown.owner.free(pointer);
    EXPECT_TRUE(grown.heap().checkInvariants());
}

TEST(SharedHeapMapping, OpenKeepsItsControlMappingOutOfTheWindow)
{
    constexpr std::size_t reservedBytes = 4U * SegmentBytes;
    mpcabi::heap::ServerHeap owner{heapName("control_out_of_window"), reservedBytes, SegmentBytes, 4U};
    const std::string name = owner.heap().name();
    const std::uintptr_t ownerBase = mpcabi::detail::addressFromPointer(owner.heap().fixedBaseAddress());
    auto* const value = static_cast<int*>(owner.malloc(sizeof(int)));
    *value = 5150;
    const std::uintptr_t valueOffset = mpcabi::detail::addressFromPointer(value) - ownerBase;

    // The published base is a range the operating system chose for a window of the heap's size and got back at once:
    // the next mapping it places itself, the opener's control mapping, goes there as well. The opener must still
    // reserve its window there, so its control mapping cannot stay in that range. Another mapping, such as a
    // sanitizer's, can take the range first now and then: that open fails with a window conflict and the test takes a
    // new range, while an opener that kept its control mapping there would fail every attempt.
    mpcabi::heap::detail::HeapControlBlock& control = HeapTestAccess::control(owner.heap());
    constexpr int attempts = 3;
    bool opened = false;
    for (int attempt = 0; (attempt < attempts) && !opened; ++attempt)
    {
        void* published = nullptr;
        {
            mpcabi::os::VirtualAddressWindow probe =
                mpcabi::os::VirtualAddressWindow::reserve(reservedBytes, SegmentBytes);
            published = probe.base();
        }
        control.fixedBaseAddress = static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(published));
        try
        {
            const mpcabi::heap::ClientHeap client{name};
            control.fixedBaseAddress = static_cast<std::uint64_t>(ownerBase);
            EXPECT_TRUE(client.heap().fixedBaseAddress() == published);
            EXPECT_EQ(readValue(mpcabi::detail::pointerFromAddress<const int>(
                          mpcabi::detail::addressFromPointer(published) + valueOffset)),
                      5150);
            opened = true;
        }
        catch (const mpcabi::heap::HeapError& error)
        {
            control.fixedBaseAddress = static_cast<std::uint64_t>(ownerBase);
            EXPECT_TRUE(mpcabi::test::isWindowConflict(error));
        }
    }
    EXPECT_TRUE(opened);
    control.fixedBaseAddress = static_cast<std::uint64_t>(ownerBase);
    owner.free(value);
    EXPECT_TRUE(owner.heap().checkInvariants());
}

TEST(SharedHeapMapping, OpenRejectsGeometryChangedAfterTheWindowWasReserved)
{
    // Two of four segments reserved, so a larger reservedBytes still passes the geometry checks.
    mpcabi::heap::ServerHeap owner{heapName("changed_after_reserve"), 2U * SegmentBytes, SegmentBytes, 4U};
    const std::string name = owner.heap().name();
    mpcabi::heap::detail::HeapControlBlock& control = HeapTestAccess::control(owner.heap());
    const std::uint64_t ownerBase = control.fixedBaseAddress;
    const std::uint64_t reservedBytes = control.reservedBytes;
    const std::uint64_t segmentBytes = control.segmentBytes;
    const std::uint32_t maxSegments = control.maxSegments;
    // An opener in the owner's process needs another base for its window, so the test publishes a free one.
    void* const published = mpcabi::test::freeHighBase(4U * SegmentBytes);
    EXPECT_TRUE(published != nullptr);
    const std::uint64_t publishedBase = static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(published));
    const std::size_t registeredHeaps = registeredFaultMappedHeapCount();

    // A peer changes the published geometry after the opener reserved its window from it and before the opener
    // maps the control object again: the open refuses the heap, naming the field, before it registers anything.
    const auto rejectsChange = [&](std::function<void()> change, const char* const field)
    {
        control.fixedBaseAddress = publishedBase;
        HeapTestAccess::setOpenPauseForTest(&runChange, &change);
        bool rejected = false;
        try
        {
            const mpcabi::heap::ClientHeap client{name};
        }
        catch (const mpcabi::heap::HeapError& error)
        {
            rejected = (error.code() == mpcabi::detail::LastErrorCode::ProtocolMismatch) &&
                       (std::strstr(error.what(), "does not match the reserved window") != nullptr) &&
                       (std::strstr(error.what(), field) != nullptr);
        }
        catch (const std::exception&) // NOLINT(bugprone-empty-catch): rejected stays false; the test fails
        {
        }
        HeapTestAccess::setOpenPauseForTest(nullptr, nullptr);
        control.fixedBaseAddress = ownerBase;
        control.reservedBytes = reservedBytes;
        control.segmentBytes = segmentBytes;
        control.maxSegments = maxSegments;
        return rejected;
    };
    EXPECT_TRUE(rejectsChange([&control]() { control.reservedBytes = 4U * SegmentBytes; }, "reservedBytes"));
    EXPECT_TRUE(rejectsChange([&control]() { control.segmentBytes = 2U * SegmentBytes; }, "segmentBytes"));
    // 64 KiB further keeps the base aligned on every platform.
    EXPECT_TRUE(rejectsChange([&control, publishedBase]() { control.fixedBaseAddress = publishedBase + 65536U; },
                              "fixedBaseAddress"));
    EXPECT_TRUE(rejectsChange([&control]() { control.maxSegments = 3U; }, "maxSegments"));
    EXPECT_EQ(registeredFaultMappedHeapCount(), registeredHeaps);

    // Without a change, the same open succeeds.
    control.fixedBaseAddress = publishedBase;
    {
        const mpcabi::heap::ClientHeap client{name};
        control.fixedBaseAddress = ownerBase;
        EXPECT_TRUE(client.heap().fixedBaseAddress() == published);
    }
    control.fixedBaseAddress = ownerBase;

    // A caller can also learn the base before the open, from a peer or an earlier handle, and pass it: a base
    // published since is refused before anything is reserved.
    void* const learnedBase = owner.heap().fixedBaseAddress();
    control.fixedBaseAddress = publishedBase;
    bool baseRejected = false;
    try
    {
        const mpcabi::heap::ClientHeap client{name, mpcabi::test::atBase(learnedBase)};
    }
    catch (const mpcabi::heap::HeapError& error)
    {
        baseRejected = (error.code() == mpcabi::detail::LastErrorCode::ProtocolMismatch) &&
                       (std::strstr(error.what(), "fixed base address") != nullptr);
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): baseRejected stays false; the test fails
    {
    }
    control.fixedBaseAddress = ownerBase;
    EXPECT_TRUE(baseRejected);
    // Unchanged, the base passes the check and the open fails only on the owner's window in this process.
    EXPECT_TRUE(openFindsTheOwnersWindow(name, learnedBase));

    // The refused opens registered nothing.
    EXPECT_EQ(registeredFaultMappedHeapCount(), registeredHeaps);
    void* const pointer = owner.malloc(64U);
    EXPECT_TRUE(pointer != nullptr);
    owner.free(pointer);
    EXPECT_TRUE(owner.heap().checkInvariants());
}

TEST(SharedHeapMapping, SlotReuseKeepsReaderCountsBalanced)
{
    // Keeps the backend running across the heaps instead of installing it again for each one.
    const mpcabi::heap::FaultMappingGuard backend{};
    const std::size_t initialCount = registeredFaultMappedHeapCount();
    std::atomic<std::uintptr_t> target{0U};
    std::atomic<bool> stop{false};
    std::atomic<bool> started{false};
    std::thread prober{[&]()
                       {
                           while (!stop.load(std::memory_order_acquire))
                           {
                               static_cast<void>(probeFaultAddress(mpcabi::detail::pointerFromAddress<const void>(
                                   target.load(std::memory_order_acquire))));
                               started.store(true, std::memory_order_release);
                           }
                       }};

    // Heaps register and unregister while the thread probes their slots, so it must have probed at least once.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
    while ((!started.load(std::memory_order_acquire)) && (std::chrono::steady_clock::now() < deadline))
    {
        std::this_thread::yield();
    }
    EXPECT_TRUE(started.load(std::memory_order_acquire));

    std::size_t closedHeaps = 0U;
    for (std::size_t round = 0U; round < 20U; ++round)
    {
        {
            const mpcabi::heap::ServerHeap heap{heapName("slot_reuse_" + std::to_string(round)), 32768U, 8192U, 4U};
            const void* const firstSegment = heap.heap().fixedBaseAddress();
            target.store(mpcabi::detail::addressFromPointer(firstSegment) + 64U, std::memory_order_release);
            EXPECT_TRUE(probeFaultAddress(byteAt(firstSegment, 64U)) == FaultAddressResolution::AlreadyMapped);
        }
        // Closing waits for every probe inside the slot; an unbalanced reader count would never let it finish.
        ++closedHeaps;
    }
    stop.store(true, std::memory_order_release);
    prober.join();
    EXPECT_EQ(closedHeaps, 20U);
    EXPECT_EQ(registeredFaultMappedHeapCount(), initialCount);
}
