#include <atomic>
#include <chrono>
#include <cstring>
#include <exception>
#include <gtest/gtest.h>
#include <limits>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/heap/allocator.hpp>
#include <mpcabi/heap/c_api.h>
#include <mpcabi/heap/fault_mapping.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/heap/shared_structs.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/shared_initialization.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <thread>
#include <utility>
#include <vector>

static_assert(noexcept(mpcabi_last_error_code()), "C last-error code API must be noexcept in C++");
static_assert(noexcept(mpcabi_last_error_message()), "C last-error message API must be noexcept in C++");
static_assert(noexcept(mpcabi_clear_last_error()), "C last-error clear API must be noexcept in C++");
static_assert(noexcept(mpcabi_heap_create(nullptr, 0U, 0U, 0U, nullptr)), "C heap create API must be noexcept in C++");
static_assert(noexcept(mpcabi_heap_destroy(nullptr)), "C heap destroy API must be noexcept in C++");
static_assert(noexcept(mpcabi_heap_malloc(nullptr, 0U)), "C heap malloc API must be noexcept in C++");
static_assert(noexcept(mpcabi_heap_free(nullptr, nullptr)), "C heap free API must be noexcept in C++");

namespace
{
    /// Returns a heap name that is stable for one test process.
    std::string heapName(const char* const suffix)
    {
        static const std::string testRunId = std::to_string(
            static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
        return std::string{"mpcabi.test.heap."} + suffix + "." + testRunId;
    }

    bool rawPointerHeapBackendUnavailable() noexcept
    {
        return !mpcabi::heap::faultMappingBackendAvailable();
    }
} // namespace

TEST(SharedHeap, AllocatesAndFrees)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    mpcabi::heap::ServerHeap heap{heapName("alloc"), 32768U, 8192U, 4U};
    void* const pointer = heap.malloc(64U);
    EXPECT_TRUE(pointer != nullptr);
    heap.free(pointer);
    void* const pointer2 = heap.malloc(64U);
    EXPECT_TRUE(pointer2 != nullptr);
    heap.free(pointer2);
}

TEST(SharedHeap, CallocZeroInitializes)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    mpcabi::heap::ServerHeap heap{heapName("calloc"), 32768U, 8192U, 4U};
    unsigned char* const pointer = static_cast<unsigned char*>(heap.calloc(16U, sizeof(unsigned char)));
    EXPECT_TRUE(pointer != nullptr);
    bool allZero = true;
    for (std::size_t index = 0U; index < 16U; ++index)
    {
        allZero = allZero && (pointer[index] == 0U);
    }
    EXPECT_TRUE(allZero);
    heap.free(pointer);
}

TEST(SharedHeap, GrowsBySegments)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    mpcabi::heap::ServerHeap heap{heapName("grow"), 65536U, 8192U, 8U};
    std::vector<void*> pointers{};
    for (std::size_t index = 0U; index < 8U; ++index)
    {
        pointers.push_back(heap.malloc(6000U));
    }
    EXPECT_TRUE(heap.heap().segmentCount() > 1U);
    for (void* const pointer : pointers)
    {
        heap.free(pointer);
    }
}

TEST(SharedHeap, SupportsCpp17Allocator)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    mpcabi::heap::ServerHeap heap{heapName("allocator"), 32768U, 8192U, 4U};
    using Allocator = mpcabi::heap::SharedHeapAllocator<int>;
    std::vector<int, Allocator> values{Allocator{heap.heap()}};
    values.push_back(3);
    values.push_back(5);
    EXPECT_EQ(values[0], 3);
    EXPECT_EQ(values[1], 5);
}

TEST(SharedHeap, CApiAllocates)
{
    mpcabi_heap_handle* handle = nullptr;
    const mpcabi_heap_status status = mpcabi_heap_create(heapName("capi").c_str(), 32768U, 8192U, 4U, &handle);
    EXPECT_EQ(status, mpcabi_heap_status_ok);
    EXPECT_TRUE(handle != nullptr);
    int* const value = static_cast<int*>(mpcabi_heap_malloc(handle, sizeof(int)));
    EXPECT_TRUE(value != nullptr);
    *value = 17;
    EXPECT_EQ(mpcabi_heap_contains(handle, value), 1);
    EXPECT_EQ(*value, 17);
    mpcabi_heap_free(handle, value);
    mpcabi_heap_destroy(handle);
}

TEST(SharedHeap, InstallsFaultMappingGuardWhenBackendIsAvailable)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    mpcabi::heap::FaultMappingGuard guard{};
    EXPECT_TRUE(guard.installed());
}

TEST(SharedHeap, ServerHeapRejectsUnavailableFaultBackend)
{
    if (!rawPointerHeapBackendUnavailable())
    {
        return;
    }
    EXPECT_THROW((mpcabi::heap::ServerHeap{heapName("unavailable_backend"), 32768U, 8192U, 4U}),
                 mpcabi::heap::HeapError);
}

TEST(SharedHeap, MultipleFaultMappingGuardsRemainIndependentlyInstalled)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    mpcabi::heap::ServerHeap heap{heapName("multi_guard"), 32768U, 8192U, 4U};
    mpcabi::heap::FaultMappingGuard first{};
    EXPECT_TRUE(first.installed());
    {
        mpcabi::heap::FaultMappingGuard second{};
        EXPECT_TRUE(second.installed());
    }
    EXPECT_TRUE(first.installed());

    mpcabi::heap::FaultMappingGuard moved{};
    moved = std::move(first);
    EXPECT_TRUE(moved.installed());
    EXPECT_FALSE(first.installed());
}

TEST(SharedHeap, CApiReportsRawPointerSupport)
{
    mpcabi_heap_handle* handle = nullptr;
    const mpcabi_heap_status status = mpcabi_heap_create(heapName("capi_mode").c_str(), 32768U, 8192U, 4U, &handle);
    EXPECT_EQ(status, mpcabi_heap_status_ok);
    EXPECT_TRUE(handle != nullptr);
    EXPECT_EQ(mpcabi_heap_supports_raw_pointers(handle), 1);
    EXPECT_TRUE(mpcabi_heap_fixed_base_address(handle) != static_cast<uintptr_t>(0U));
    EXPECT_EQ(mpcabi_heap_reserved_bytes(handle), 32768U);
    mpcabi_heap_destroy(handle);
}


TEST(SharedHeap, RejectsInvalidCreateParameters)
{
    EXPECT_THROW((mpcabi::heap::ServerHeap{heapName("invalid_small"), 1024U, 1024U, 1U}), mpcabi::heap::HeapError);
    EXPECT_THROW((mpcabi::heap::ServerHeap{heapName("invalid_reserved"), 8192U, 16384U, 1U}), mpcabi::heap::HeapError);
    EXPECT_THROW((mpcabi::heap::ServerHeap{heapName("invalid_segments"), 8192U, 8192U, 0U}), mpcabi::heap::HeapError);
    EXPECT_THROW((mpcabi::heap::ServerHeap{heapName("invalid_backed_capacity"), 32768U, 8192U, 2U}),
                 mpcabi::heap::HeapError);
}

TEST(SharedHeap, ClientHeapRejectsAlreadyOccupiedFixedAddress)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    const std::string name = heapName("client_fixed_address_conflict");
    mpcabi::heap::ServerHeap server{name, 32768U, 8192U, 4U};
    EXPECT_THROW((mpcabi::heap::ClientHeap{name}), mpcabi::os::Error);
}

TEST(SharedHeap, ZeroAllocationReturnsNull)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    mpcabi::heap::ServerHeap heap{heapName("zero"), 32768U, 8192U, 4U};
    EXPECT_TRUE(heap.malloc(0U) == nullptr);
}

TEST(SharedHeap, CallocOverflowThrows)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    mpcabi::heap::ServerHeap heap{heapName("calloc_overflow"), 32768U, 8192U, 4U};
    EXPECT_THROW(heap.calloc(std::numeric_limits<std::size_t>::max(), 2U), mpcabi::heap::HeapError);
}

TEST(SharedHeap, MallocAlignmentOverflowThrows)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    mpcabi::heap::ServerHeap heap{heapName("malloc_align_overflow"), 32768U, 8192U, 4U};
    EXPECT_THROW(heap.malloc(std::numeric_limits<std::size_t>::max()), mpcabi::heap::HeapError);
    EXPECT_THROW(heap.malloc(std::numeric_limits<std::size_t>::max() - 1U), mpcabi::heap::HeapError);
}

TEST(SharedHeap, CApiMallocAlignmentOverflowFails)
{
    mpcabi_heap_handle* handle = nullptr;
    const mpcabi_heap_status status =
        mpcabi_heap_create(heapName("capi_malloc_align_overflow").c_str(), 32768U, 8192U, 4U, &handle);
    EXPECT_EQ(status, mpcabi_heap_status_ok);
    EXPECT_TRUE(handle != nullptr);
    EXPECT_TRUE(mpcabi_heap_malloc(handle, std::numeric_limits<std::size_t>::max()) == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_error_invalid_argument);
    mpcabi_heap_destroy(handle);
}

TEST(SharedHeap, ReusesAndCoalescesFreedBlocks)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    mpcabi::heap::ServerHeap heap{heapName("coalesce"), 32768U, 8192U, 4U};
    void* const first = heap.malloc(512U);
    void* const second = heap.malloc(512U);
    void* const third = heap.malloc(512U);
    EXPECT_TRUE(first != nullptr);
    EXPECT_TRUE(second != nullptr);
    EXPECT_TRUE(third != nullptr);
    heap.free(second);
    void* const reused = heap.malloc(256U);
    EXPECT_TRUE(reused != nullptr);
    heap.free(first);
    heap.free(reused);
    heap.free(third);
    void* const merged = heap.malloc(1200U);
    EXPECT_TRUE(merged != nullptr);
    heap.free(merged);
}

TEST(SharedHeap, ExhaustionThrowsAfterConfiguredSegments)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    mpcabi::heap::ServerHeap heap{heapName("exhaust"), 8192U, 8192U, 1U};
    EXPECT_THROW(heap.malloc(9000U), mpcabi::heap::HeapError);
}

TEST(SharedHeapFaultMapping, ReportsConfiguredFaultBackend)
{
    const mpcabi::heap::FaultMappingBackend backend = mpcabi::heap::configuredFaultMappingBackend();
    EXPECT_EQ(static_cast<int>(MPCABI_EXPECTED_FAULT_BACKEND), static_cast<int>(backend));
}

TEST(SharedHeap, InvariantCheckerSurvivesAllocationStress)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    mpcabi::heap::ServerHeap heap{heapName("stress"), 131072U, 8192U, 16U};
    std::vector<void*> pointers{};
    pointers.reserve(96U);
    for (std::size_t index = 0U; index < 96U; ++index)
    {
        const std::size_t bytes = 16U + ((index * 37U) % 1024U);
        void* const pointer = heap.malloc(bytes);
        EXPECT_TRUE(pointer != nullptr);
        pointers.push_back(pointer);
        EXPECT_TRUE(heap.heap().checkInvariants());
        if ((index % 3U) == 2U)
        {
            heap.free(pointers[index - 1U]);
            pointers[index - 1U] = nullptr;
            EXPECT_TRUE(heap.heap().checkInvariants());
        }
    }
    for (void* const pointer : pointers)
    {
        if (pointer != nullptr)
        {
            heap.free(pointer);
            EXPECT_TRUE(heap.heap().checkInvariants());
        }
    }
}

TEST(SharedHeapCAbi, LastErrorRecordsInvalidArgument)
{
    mpcabi_clear_last_error();
    const mpcabi_heap_status status = mpcabi_heap_create(nullptr, 32768U, 8192U, 4U, nullptr);
    EXPECT_EQ(status, mpcabi_heap_status_invalid_argument);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_error_invalid_argument);
    EXPECT_TRUE(std::strlen(mpcabi_last_error_message()) > 0U);
    mpcabi_clear_last_error();
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_error_none);
}

TEST(SharedHeapCAbi, ExhaustionSetsLastErrorAndDoesNotThrowAcrossCAbi)
{
    mpcabi_clear_last_error();
    mpcabi_heap_handle* handle = nullptr;
    const mpcabi_heap_status status = mpcabi_heap_create(heapName("capi_exhaust").c_str(), 8192U, 8192U, 1U, &handle);
    EXPECT_EQ(status, mpcabi_heap_status_ok);
    EXPECT_TRUE(handle != nullptr);
    void* const pointer = mpcabi_heap_malloc(handle, 9000U);
    EXPECT_TRUE(pointer == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_error_exhausted);
    EXPECT_TRUE(std::strlen(mpcabi_last_error_message()) > 0U);
    mpcabi_heap_destroy(handle);
}

TEST(SharedHeap, ServerHeapUnlinksControlAndSegmentsOnDestruction)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    const std::string name = heapName("server_owner_cleanup");
    {
        mpcabi::heap::ServerHeap heap{name, 32768U, 8192U, 4U};
        void* const pointer = heap.malloc(64U);
        EXPECT_TRUE(pointer != nullptr);
        heap.free(pointer);
    }
    EXPECT_THROW(mpcabi::heap::SharedHeap::fixedLayoutOfExistingServerHeap(name), mpcabi::heap::HeapError);
}

TEST(SharedHeap, ServerHeapRejectsDuplicateOwnerWhileExistingOwnerIsAlive)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    const std::string name = heapName("duplicate_owner");
    mpcabi::heap::ServerHeap owner{name, 32768U, 8192U, 4U};
    EXPECT_THROW((mpcabi::heap::ServerHeap{name, 32768U, 8192U, 4U}), mpcabi::os::Error);
}

TEST(SharedHeapCAbi, RejectsReservedSizeAboveConfiguredSegmentCapacity)
{
    mpcabi_heap_handle* handle = nullptr;
    const mpcabi_heap_status status =
        mpcabi_heap_create(heapName("capi_invalid_backed_capacity").c_str(), 32768U, 8192U, 2U, &handle);
    EXPECT_EQ(status, mpcabi_heap_status_invalid_argument);
    EXPECT_TRUE(handle == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_error_invalid_argument);
}

TEST(SharedHeapCAbi, DuplicateCreateReturnsEnumErrorCode)
{
    const std::string name = heapName("capi_duplicate_owner");
    mpcabi_clear_last_error();

    mpcabi_heap_handle* first = nullptr;
    EXPECT_EQ(mpcabi_heap_create(name.c_str(), 32768U, 8192U, 4U, &first), mpcabi_heap_status_ok);
    EXPECT_TRUE(first != nullptr);

    mpcabi_heap_handle* second = nullptr;
    const mpcabi_heap_status duplicateStatus = mpcabi_heap_create(name.c_str(), 32768U, 8192U, 4U, &second);
    EXPECT_EQ(duplicateStatus, mpcabi_heap_status_os_error);
    EXPECT_TRUE(second == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_error_os_error);

    mpcabi_heap_destroy(first);
}

TEST(SharedHeap, FixedLayoutWaitsForInitializationState)
{
    constexpr std::size_t reservedBytes = 32768U;
    constexpr std::size_t segmentBytes = 8192U;
    constexpr std::size_t maxSegments = 4U;
    const std::string name = heapName("fixed_layout_waits");
    const std::string controlName = name + ".heap.control";

    mpcabi::os::SharedMemory memory =
        mpcabi::os::SharedMemory::createNew(controlName.c_str(), sizeof(mpcabi::heap::HeapControlBlock));
    auto* const control = static_cast<mpcabi::heap::HeapControlBlock*>(memory.data());
    auto* const controlBytes = static_cast<unsigned char*>(memory.data());
    for (std::size_t index = 0U; index < sizeof(*control); ++index)
    {
        controlBytes[index] = 0U;
    }
    new (&control->magic) std::atomic<std::uint64_t>{0U};
    mpcabi::os::reconstructSharedInitializationState(control->initState,
                                                     mpcabi::os::SharedInitializationState::Initializing);
    new (&control->layoutVersion) std::atomic<std::uint32_t>{1U};
    control->reservedBytes = reservedBytes;
    control->segmentBytes = segmentBytes;
    control->fixedBaseAddress = static_cast<std::uint64_t>(0x10000000U);
    control->fixedAddressRequired = 1U;
    control->pageBytes = 4096U;
    control->maxSegments = static_cast<std::uint32_t>(maxSegments);
    new (&control->segmentCount) std::atomic<std::uint32_t>{0U};

    std::atomic<bool> completed{false};
    std::exception_ptr failure{};
    mpcabi::heap::SharedHeapFixedLayout layout{};
    std::thread opener{[&]()
                       {
                           try
                           {
                               layout = mpcabi::heap::SharedHeap::fixedLayoutOfExistingServerHeap(name);
                               completed.store(true, std::memory_order_release);
                           }
                           catch (...)
                           {
                               failure = std::current_exception();
                           }
                       }};

    std::this_thread::sleep_for(std::chrono::milliseconds{25});
    EXPECT_FALSE(completed.load(std::memory_order_acquire));
    control->magic.store(mpcabi::heap::HeapControlMagic, std::memory_order_release);
    mpcabi::os::publishSharedInitializationReady(control->initState);

    opener.join();
    EXPECT_TRUE(failure == nullptr);
    EXPECT_TRUE(completed.load(std::memory_order_acquire));
    EXPECT_TRUE(layout.baseAddress == mpcabi::detail::pointerFromAddress<void>(0x10000000U));
    EXPECT_EQ(layout.reservedBytes, reservedBytes);
}


TEST(SharedHeap, CreationPublishesInitialSegmentBeforeRawPointerCapability)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    constexpr std::size_t reservedBytes = 16384U;
    constexpr std::size_t segmentBytes = 8192U;
    const std::string name = heapName("initial_segment_ready");
    mpcabi::heap::ServerHeap serverHeap{name, reservedBytes, segmentBytes, 2U};

    EXPECT_EQ(serverHeap.heap().segmentCount(), 1U);
    EXPECT_TRUE(serverHeap.heap().supportsRawPointers());
    const mpcabi::heap::SharedHeapFixedLayout layout =
        mpcabi::heap::SharedHeap::fixedLayoutOfExistingServerHeap(name);
    EXPECT_TRUE(layout.baseAddress == serverHeap.heap().fixedBaseAddress());
    EXPECT_EQ(layout.reservedBytes, reservedBytes);
}


TEST(SharedHeap, DirectDoubleFreeDoesNotCorruptAllocator)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    mpcabi::heap::ServerHeap heap{heapName("double_free_guard"), 32768U, 8192U, 4U};
    void* const pointer = heap.malloc(128U);
    EXPECT_TRUE(pointer != nullptr);
    heap.free(pointer);
    EXPECT_TRUE(heap.heap().checkInvariants());
    heap.free(pointer);
    EXPECT_TRUE(heap.heap().checkInvariants());
    void* const reused = heap.malloc(128U);
    EXPECT_TRUE(reused != nullptr);
    heap.free(reused);
}

TEST(SharedHeap, InvariantCheckerSupportsMoreThan4096Blocks)
{
    if (rawPointerHeapBackendUnavailable())
    {
        return;
    }
    constexpr std::size_t SegmentBytes = 2U * 1024U * 1024U;
    mpcabi::heap::ServerHeap heap{heapName("many_blocks"), SegmentBytes, SegmentBytes, 1U};
    std::vector<void*> allocations{};
    allocations.reserve(4200U);
    for (std::size_t index = 0U; index < 4200U; ++index)
    {
        void* const pointer = heap.malloc(1U);
        EXPECT_TRUE(pointer != nullptr);
        allocations.push_back(pointer);
    }
    EXPECT_TRUE(heap.heap().checkInvariants());
    for (void* const pointer : allocations)
    {
        heap.free(pointer);
    }
    EXPECT_TRUE(heap.heap().checkInvariants());
}
