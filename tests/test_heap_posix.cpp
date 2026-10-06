#include <atomic>
#include <chrono>
#include <gtest/gtest.h>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace
{
    /// Returns a heap name that is stable for one test process.
    std::string heapName(const char* const suffix)
    {
        static const std::string testRunId = std::to_string(
            static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
        return std::string{"mpcabi.test.heap.posix."} + suffix + "." + testRunId;
    }

    std::size_t hostPageBytesForTest() noexcept
    {
        const long value = ::sysconf(_SC_PAGESIZE);
        return (value <= 0L) ? 4096U : static_cast<std::size_t>(value);
    }
} // namespace

TEST(SharedHeap, MapsSegmentAtFixedAddress)
{
    constexpr std::size_t bytes = 8192U;
    void* const reservation = ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT_TRUE(reservation != MAP_FAILED);
    mpcabi::heap::SharedHeap heap =
        mpcabi::heap::SharedHeap::createOrOpenAt(heapName("fixed"), bytes, bytes, 1U, reservation);
    void* const pointer = heap.malloc(64U);
    EXPECT_TRUE(pointer >= reservation);
    EXPECT_TRUE(pointer < static_cast<void*>(static_cast<unsigned char*>(reservation) + bytes));
    heap.free(pointer);
}

TEST(SharedHeap, FaultResolverHandlesMultipleFixedHeaps)
{
    constexpr std::size_t bytes = 16384U;
    void* const reservation0 = ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT_TRUE(reservation0 != MAP_FAILED);
    void* const reservation1 = ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT_TRUE(reservation1 != MAP_FAILED);

    mpcabi::heap::SharedHeap heap0 =
        mpcabi::heap::SharedHeap::createOrOpenAt(heapName("fault_multi_0"), bytes, 8192U, 2U, reservation0);
    mpcabi::heap::SharedHeap heap1 =
        mpcabi::heap::SharedHeap::createOrOpenAt(heapName("fault_multi_1"), bytes, 8192U, 2U, reservation1);

    EXPECT_TRUE(mpcabi::heap::registeredFaultMappedHeapCount() >= 2U);
    EXPECT_TRUE(mpcabi::heap::probeFaultAddress(static_cast<unsigned char*>(reservation0) + 64U) ==
                mpcabi::heap::FaultAddressResolution::AlreadyMappedCommittedRange);
    EXPECT_TRUE(mpcabi::heap::probeFaultAddress(static_cast<unsigned char*>(reservation1) + 64U) ==
                mpcabi::heap::FaultAddressResolution::AlreadyMappedCommittedRange);
    EXPECT_TRUE(mpcabi::heap::probeFaultAddress(static_cast<unsigned char*>(reservation1) + 9000U) ==
                mpcabi::heap::FaultAddressResolution::InReservedButUncommitted);
    EXPECT_TRUE(mpcabi::heap::probeFaultAddress(mpcabi::detail::pointerFromAddress<void>(static_cast<std::uintptr_t>(
                    0x12345U))) == mpcabi::heap::FaultAddressResolution::NotInRegisteredHeap);
}

TEST(SharedHeap, FaultResolverTreatsCommittedRangeAsSeveralPages)
{
    constexpr std::size_t reservedBytes = 32768U;
    constexpr std::size_t segmentBytes = 16384U;
    void* const reservation = ::mmap(nullptr, reservedBytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT_TRUE(reservation != MAP_FAILED);

    mpcabi::heap::SharedHeap heap =
        mpcabi::heap::SharedHeap::createOrOpenAt(heapName("fault_pages"), reservedBytes, segmentBytes, 2U, reservation);

    EXPECT_TRUE(mpcabi::heap::probeFaultAddress(static_cast<unsigned char*>(reservation) + 128U) ==
                mpcabi::heap::FaultAddressResolution::AlreadyMappedCommittedRange);
    EXPECT_TRUE(mpcabi::heap::probeFaultAddress(static_cast<unsigned char*>(reservation) + 8192U + 128U) ==
                mpcabi::heap::FaultAddressResolution::AlreadyMappedCommittedRange);
    EXPECT_TRUE(mpcabi::heap::probeFaultAddress(static_cast<unsigned char*>(reservation) + segmentBytes + 128U) ==
                mpcabi::heap::FaultAddressResolution::InReservedButUncommitted);
}

TEST(SharedHeap, FixedAddressHeapReportsRawPointerCapability)
{
    constexpr std::size_t bytes = 8192U;
    void* const reservation = ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT_TRUE(reservation != MAP_FAILED);
    mpcabi::heap::SharedHeap heap =
        mpcabi::heap::SharedHeap::createOrOpenAt(heapName("raw_capability"), bytes, bytes, 1U, reservation);
    EXPECT_TRUE(heap.supportsRawPointers());
    EXPECT_TRUE(heap.fixedBaseAddress() == reservation);
}

TEST(SharedHeap, FaultRegistryProbeIsConcurrent)
{
    constexpr std::size_t bytes = 16384U;
    void* const reservation = ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT_TRUE(reservation != MAP_FAILED);
    mpcabi::heap::SharedHeap heap =
        mpcabi::heap::SharedHeap::createOrOpenAt(heapName("fault_concurrent_probe"), bytes, 8192U, 2U, reservation);
    std::atomic<int> successfulProbes{0};
    auto probeFunction = [&reservation, &successfulProbes]()
    {
        for (std::size_t index = 0U; index < 64U; ++index)
        {
            const mpcabi::heap::FaultAddressResolution resolution =
                mpcabi::heap::probeFaultAddress(static_cast<unsigned char*>(reservation) + 128U);
            if (resolution == mpcabi::heap::FaultAddressResolution::AlreadyMappedCommittedRange)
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



TEST(SharedHeap, FaultRegistryUnregisterIsConcurrentWithProbe)
{
    constexpr std::size_t bytes = 8192U;
    void* const reservation = ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT_TRUE(reservation != MAP_FAILED);

    mpcabi::heap::HeapControlBlock control{};
    control.magic.store(mpcabi::heap::HeapControlMagic, std::memory_order_release);
    control.reservedBytes = bytes;
    control.segmentBytes = bytes;
    control.fixedBaseAddress = static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(reservation));
    control.fixedAddressRequired = 1U;
    control.maxSegments = 1U;
    control.segmentCount.store(1U, std::memory_order_release);
    control.segments[0].active.store(1U, std::memory_order_release);
    control.segments[0].bytes = bytes;
    control.segments[0].objectId = 0U;
    control.segments[0].committed.store(1U, std::memory_order_release);

    const std::string name = heapName("fault_unregister_probe");
    EXPECT_TRUE(mpcabi::heap::registerFaultMappedHeap(name.c_str(), control) ==
                mpcabi::heap::FaultAddressResolution::AlreadyMappedCommittedRange);
    mpcabi::heap::noteFaultMappedSegment(control, 0U);

    std::atomic<bool> stop{false};
    std::atomic<int> acceptedProbes{0};
    std::thread probeThread{[&]() {
        while (!stop.load(std::memory_order_acquire))
        {
            const mpcabi::heap::FaultAddressResolution resolution =
                mpcabi::heap::probeFaultAddress(static_cast<unsigned char*>(reservation) + 128U);
            if ((resolution == mpcabi::heap::FaultAddressResolution::NotInRegisteredHeap) ||
                (resolution == mpcabi::heap::FaultAddressResolution::AlreadyMappedCommittedRange) ||
                (resolution == mpcabi::heap::FaultAddressResolution::MappedCommittedRange))
            {
                acceptedProbes.fetch_add(1, std::memory_order_acq_rel);
            }
        }
    }};

    for (std::size_t iteration = 0U; iteration < 128U; ++iteration)
    {
        mpcabi::heap::unregisterFaultMappedHeap(control);
        EXPECT_TRUE(mpcabi::heap::registerFaultMappedHeap(name.c_str(), control) ==
                    mpcabi::heap::FaultAddressResolution::AlreadyMappedCommittedRange);
        mpcabi::heap::noteFaultMappedSegment(control, 0U);
    }

    stop.store(true, std::memory_order_release);
    probeThread.join();
    EXPECT_TRUE(acceptedProbes.load(std::memory_order_acquire) > 0);
    mpcabi::heap::unregisterFaultMappedHeap(control);
    static_cast<void>(::munmap(reservation, bytes));
}

TEST(SharedHeap, CreateOrOpenRejectsExistingHeapLayoutMismatch)
{
    constexpr std::size_t bytes = 8192U;
    const std::string name = heapName("layout_mismatch");
    void* const firstReservation = ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT_TRUE(firstReservation != MAP_FAILED);
    mpcabi::heap::SharedHeap heap =
        mpcabi::heap::SharedHeap::createOrOpenAt(name, bytes, bytes, 1U, firstReservation);

    void* const secondReservation = ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT_TRUE(secondReservation != MAP_FAILED);
    EXPECT_THROW((mpcabi::heap::SharedHeap::createOrOpenAt(name, bytes, bytes, 1U, secondReservation)),
                 mpcabi::heap::HeapError);
    static_cast<void>(::munmap(secondReservation, bytes));
    EXPECT_THROW((mpcabi::heap::SharedHeap::createOrOpenAt(name, bytes * 2U, bytes, 2U, firstReservation)),
                 mpcabi::heap::HeapError);
}

TEST(SharedHeap, RejectsHeapSizesNotAlignedToPageSize)
{
    const std::size_t pageBytes = hostPageBytesForTest();
    const std::size_t alignedBytes = pageBytes * 2U;
    EXPECT_THROW((mpcabi::heap::ServerHeap{heapName("unaligned_reserved"), alignedBytes + 1U, alignedBytes, 1U}),
                 mpcabi::heap::HeapError);
    EXPECT_THROW((mpcabi::heap::ServerHeap{heapName("unaligned_segment"), alignedBytes, pageBytes + 1U, 1U}),
                 mpcabi::heap::HeapError);
}

TEST(SharedHeap, FaultMappedHeapRegistrationFailureThrows)
{
    constexpr std::size_t registryCapacity = 16U;
    constexpr std::size_t bytes = 8192U;
    std::vector<mpcabi::heap::SharedHeap> heaps{};
    heaps.reserve(registryCapacity);

    const std::size_t initialCount = mpcabi::heap::registeredFaultMappedHeapCount();
    const std::size_t heapsToCreate = (initialCount < registryCapacity) ? (registryCapacity - initialCount) : 0U;
    for (std::size_t index = 0U; index < heapsToCreate; ++index)
    {
        void* const reservation = ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        EXPECT_TRUE(reservation != MAP_FAILED);
        try
        {
            const std::string name = heapName((std::string{"registry_full_"} + std::to_string(index)).c_str());
            heaps.push_back(mpcabi::heap::SharedHeap::createOrOpenAt(name, bytes, bytes, 1U, reservation));
        }
        catch (...)
        {
            static_cast<void>(::munmap(reservation, bytes));
            throw;
        }
    }

    void* const extraReservation = ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT_TRUE(extraReservation != MAP_FAILED);
    EXPECT_THROW((mpcabi::heap::SharedHeap::createOrOpenAt(heapName("registry_full_extra"), bytes, bytes, 1U,
                                                          extraReservation)),
                 mpcabi::heap::HeapError);
    static_cast<void>(::munmap(extraReservation, bytes));
}
