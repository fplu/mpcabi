#include "support/heap_addresses.hpp"
#include "support/heap_fault_backend.hpp"
#include "support/heap_sync_child.hpp"
#include "support/process.hpp"
#include "support/sync_test_block.hpp"
#include "support/test_main.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <gtest/gtest.h>
#include <limits>
#include <mpcabi/c_api.h>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/heap/allocator.hpp>
#include <mpcabi/heap/detail/fault_registry.hpp>
#include <mpcabi/heap/detail/shared_structs.hpp>
#include <mpcabi/heap/detail/testing.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/os/virtual_memory.hpp>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

static_assert(noexcept(mpcabi_last_error_code()), "C last-error code API must be noexcept in C++");
static_assert(noexcept(mpcabi_last_error_message()), "C last-error message API must be noexcept in C++");
static_assert(noexcept(mpcabi_last_error_clear()), "C last-error clear API must be noexcept in C++");
static_assert(noexcept(mpcabi_heap_create(nullptr, 0U, 0U, 0U, nullptr, nullptr)),
              "C heap create API must be noexcept in C++");
static_assert(noexcept(mpcabi_heap_close(nullptr)), "C heap close API must be noexcept in C++");
static_assert(noexcept(mpcabi_heap_malloc(nullptr, 0U)), "C heap malloc API must be noexcept in C++");
static_assert(noexcept(mpcabi_heap_free(nullptr, nullptr)), "C heap free API must be noexcept in C++");

namespace
{
    /// Returns a heap name that is stable for one test process.
    std::string heapName(const char* const suffix)
    {
        static const std::string testRunId = std::to_string(
            static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
            1000000000ULL);
        return std::string{"mpcabi.test.heap."} + suffix + "." + testRunId;
    }

    const char* faultBackendModeName(const mpcabi::heap::detail::FaultBackendMode mode) noexcept
    {
        switch (mode)
        {
        case mpcabi::heap::detail::FaultBackendMode::NotRunning:
            return "not running";
        case mpcabi::heap::detail::FaultBackendMode::VectoredExceptionHandler:
            return "vectored exception handler";
        case mpcabi::heap::detail::FaultBackendMode::SignalHandler:
            return "SIGSEGV handler";
        case mpcabi::heap::detail::FaultBackendMode::Userfaultfd:
            return "userfaultfd";
        case mpcabi::heap::detail::FaultBackendMode::UserfaultfdUserModeOnly:
            return "userfaultfd, user-mode-only";
        }
        return "unknown";
    }

    std::size_t hostPageBytes() noexcept
    {
#if defined(_WIN32)
        SYSTEM_INFO info{};
        ::GetSystemInfo(&info);
        return static_cast<std::size_t>(info.dwPageSize);
#else
        const long value = ::sysconf(_SC_PAGESIZE);
        return (value <= 0L) ? 4096U : static_cast<std::size_t>(value);
#endif
    }

    /// True when no shared-memory object named `name` exists any more: opening it fails with NotFound.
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

    /// True when `create` throws HeapError with `expected`, the code of an argument check, and not the error of an
    /// operating-system call such as a reservation.
    template <typename TCreate>
    bool rejectsWith(const mpcabi::detail::LastErrorCode expected, const TCreate& create)
    {
        try
        {
            create();
        }
        catch (const mpcabi::heap::HeapError& error)
        {
            return error.code() == expected;
        }
        catch (const std::exception&)
        {
            return false;
        }
        return false;
    }

    template <typename TCreate>
    bool rejectsAsInvalidArgument(const TCreate& create)
    {
        return rejectsWith(mpcabi::detail::LastErrorCode::InvalidArgument, create);
    }

    /// True when an allocation returned `pointer`, null, with last error `code`.
    bool failedWith(const void* const pointer, const mpcabi::detail::LastErrorCode code) noexcept
    {
        return (pointer == nullptr) && (mpcabi::detail::lastErrorCode() == code);
    }

    /// The code and message of the HeapError that `construct` throws; code None when it throws anything else or
    /// nothing, since a HeapError never carries None.
    template <typename TConstruct>
    std::pair<mpcabi::detail::LastErrorCode, std::string> heapErrorOf(const TConstruct& construct)
    {
        try
        {
            construct();
        }
        catch (const mpcabi::heap::HeapError& error)
        {
            return {error.code(), error.what()};
        }
        catch (const std::exception& error)
        {
            return {mpcabi::detail::LastErrorCode::None, error.what()};
        }
        return {mpcabi::detail::LastErrorCode::None, std::string{}};
    }

    /// True when `text` contains `part`.
    bool mentions(const std::string& text, const std::string& part)
    {
        return text.find(part) != std::string::npos;
    }
} // namespace

TEST(SharedHeap, AllocatesAndFrees)
{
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
    mpcabi::heap::ServerHeap heap{heapName("grow"), 65536U, 8192U, 8U};
    std::vector<void*> pointers{};
    pointers.reserve(8U);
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
    mpcabi::heap::ServerHeap heap{heapName("allocator"), 32768U, 8192U, 4U};
    using Allocator = mpcabi::heap::SharedHeapAllocator<int>;
    std::vector<int, Allocator> values{Allocator{heap.heap()}};
    values.push_back(3);
    values.push_back(5);
    EXPECT_EQ(values[0], 3);
    EXPECT_EQ(values[1], 5);
}

TEST(SharedHeap, InstallsFaultMappingGuardWhenBackendIsAvailable)
{
    mpcabi::heap::FaultMappingGuard guard{};
    EXPECT_TRUE(guard.installed());
}

TEST(SharedHeap, MultipleFaultMappingGuardsRemainIndependentlyInstalled)
{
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
    // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move): the moved-from state is tested
    EXPECT_FALSE(first.installed());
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
    const std::string name = heapName("client_fixed_address_conflict");
    mpcabi::heap::ServerHeap server{name, 32768U, 8192U, 4U};
    bool conflict = false;
    try
    {
        const mpcabi::heap::ClientHeap client{name};
    }
    catch (const mpcabi::heap::HeapError& error)
    {
        conflict = mpcabi::test::isWindowConflict(error);
    }
    EXPECT_TRUE(conflict);
}

TEST(SharedHeap, ZeroAllocationReturnsNull)
{
    mpcabi::heap::ServerHeap heap{heapName("zero"), 32768U, 8192U, 4U};
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(heap.malloc(0U), mpcabi::detail::LastErrorCode::InvalidArgument));
}

TEST(SharedHeap, CallocOverflowReturnsNull)
{
    mpcabi::heap::ServerHeap heap{heapName("calloc_overflow"), 32768U, 8192U, 4U};
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(heap.calloc(std::numeric_limits<std::size_t>::max(), 2U),
                           mpcabi::detail::LastErrorCode::InvalidArgument));
}

TEST(SharedHeap, MallocAlignmentOverflowReturnsNull)
{
    mpcabi::heap::ServerHeap heap{heapName("malloc_align_overflow"), 32768U, 8192U, 4U};
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(heap.malloc(std::numeric_limits<std::size_t>::max()),
                           mpcabi::detail::LastErrorCode::InvalidArgument));
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(heap.malloc(std::numeric_limits<std::size_t>::max() - 1U),
                           mpcabi::detail::LastErrorCode::InvalidArgument));
}

TEST(SharedHeap, ReusesAndCoalescesFreedBlocks)
{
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

TEST(SharedHeap, ExhaustionReturnsNullAfterConfiguredSegments)
{
    mpcabi::heap::ServerHeap heap{heapName("exhaust"), 8192U, 8192U, 1U};
    void* const all = heap.malloc(heap.heap().maxAllocationBytes());
    EXPECT_TRUE(all != nullptr);
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(heap.malloc(64U), mpcabi::detail::LastErrorCode::Exhausted));
    heap.free(all);
}

TEST(SharedHeapFaultMapping, ReportsConfiguredFaultBackend)
{
    const mpcabi::heap::FaultMappingBackend backend = mpcabi::heap::configuredFaultMappingBackend();
    EXPECT_EQ(static_cast<int>(MPCABI_EXPECTED_FAULT_BACKEND), static_cast<int>(backend));
}

TEST(SharedHeapFaultMapping, BackendAvailableWhenRequired)
{
    // main() runs the suite only where the backend runs; with MPCABI_REQUIRE_FAULT_BACKEND=1 it fails otherwise.
    EXPECT_TRUE(mpcabi::heap::faultMappingBackendAvailable());
    const mpcabi::heap::FaultMappingGuard guard{};
    EXPECT_TRUE(guard.installed());
    std::printf("fault mapping backend mode: %s%s\n",
                faultBackendModeName(mpcabi::heap::detail::HeapTestAccess::faultBackendMode()),
                mpcabi::test::requireFaultBackend() ? " (required)" : "");
}

namespace
{
#if defined(_WIN32)
    /// Error of a system call given a buffer that user-mode code could not touch either.
    constexpr int BadUserBufferError = static_cast<int>(ERROR_NOACCESS);
#else
    constexpr int BadUserBufferError = EFAULT;
#endif

    /// An anonymous pipe, through which the kernel reads and writes the memory it is given.
    class SystemPipe final
    {
      public:
        SystemPipe()
        {
#if defined(_WIN32)
            EXPECT_TRUE(::CreatePipe(&read_, &write_, nullptr, 65536U) != FALSE);
#else
            EXPECT_EQ(::pipe(descriptors_.data()), 0);
#endif
        }

        ~SystemPipe()
        {
#if defined(_WIN32)
            static_cast<void>(::CloseHandle(read_));
            static_cast<void>(::CloseHandle(write_));
#else
            static_cast<void>(::close(descriptors_[0]));
            static_cast<void>(::close(descriptors_[1]));
#endif
        }

        SystemPipe(const SystemPipe&) = delete;
        SystemPipe& operator=(const SystemPipe&) = delete;

        /// Bytes written from `data`, or -1 with error() set.
        long long write(const void* const data, const std::size_t bytes) noexcept
        {
#if defined(_WIN32)
            DWORD written = 0U;
            if (::WriteFile(write_, data, static_cast<DWORD>(bytes), &written, nullptr) == FALSE)
            {
                error_ = static_cast<int>(::GetLastError());
                return -1;
            }
            return static_cast<long long>(written);
#else
            const ssize_t written = ::write(descriptors_[1], data, bytes);
            error_ = (written < 0) ? errno : 0;
            return static_cast<long long>(written);
#endif
        }

        /// Bytes read into `data`, or -1 with error() set.
        long long read(void* const data, const std::size_t bytes) noexcept
        {
#if defined(_WIN32)
            DWORD received = 0U;
            if (::ReadFile(read_, data, static_cast<DWORD>(bytes), &received, nullptr) == FALSE)
            {
                error_ = static_cast<int>(::GetLastError());
                return -1;
            }
            return static_cast<long long>(received);
#else
            const ssize_t received = ::read(descriptors_[0], data, bytes);
            error_ = (received < 0) ? errno : 0;
            return static_cast<long long>(received);
#endif
        }

        /// errno or GetLastError() of the last failed call.
        int error() const noexcept
        {
            return error_;
        }

      private:
#if defined(_WIN32)
        HANDLE read_ = nullptr;
        HANDLE write_ = nullptr;
#else
        std::array<int, 2U> descriptors_{{-1, -1}};
#endif
        int error_ = 0;
    };

    /// What the kernel did with the first byte of a window that an open has reserved but not registered yet.
    struct EarlyAccess final
    {
        void* window;
        long long copied;
        int error;
    };

    /// HeapTestAccess::Pause of AccessBeforeRegistrationFaults: has the kernel copy that byte into a pipe.
    void accessWindowEarly(void* const context)
    {
        auto& early = *static_cast<EarlyAccess*>(context);
        SystemPipe pipe{};
        early.copied = pipe.write(early.window, 1U);
        early.error = pipe.error();
    }
} // namespace

TEST(SharedHeapFaultMapping, AccessBeforeRegistrationFaults)
{
    // userfaultfd serves only a registered window, so before that a touch must fault, not read a private zero page.
    constexpr std::size_t bytes = 16384U;
    mpcabi::heap::ServerHeap owner{heapName("early_access"), bytes, bytes, 1U};
    mpcabi::heap::detail::HeapControlBlock& control = mpcabi::heap::detail::HeapTestAccess::control(owner.heap());
    const std::uint64_t ownerBase = control.fixedBaseAddress;
    // An opener in the owner's process needs another base for its window.
    EarlyAccess early{mpcabi::test::freeHighBase(bytes), 0, 0};
    EXPECT_TRUE(early.window != nullptr);
    control.fixedBaseAddress = static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(early.window));
    mpcabi::heap::detail::HeapTestAccess::setOpenPauseForTest(&accessWindowEarly, &early);
    bool opened = false;
    try
    {
        const mpcabi::heap::ClientHeap client{owner.heap().name()};
        opened = true;
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): opened stays false; the test fails
    {
    }
    mpcabi::heap::detail::HeapTestAccess::setOpenPauseForTest(nullptr, nullptr);
    control.fixedBaseAddress = ownerBase;
    EXPECT_TRUE(opened);
    EXPECT_EQ(early.copied, -1LL);
    EXPECT_EQ(early.error, BadUserBufferError);
}

TEST(SharedHeapFaultMapping, SystemCallsSucceedOnLazySegmentsAfterRefresh)
{
    constexpr std::size_t segmentBytes = 16384U;
    constexpr std::size_t messageBytes = 256U;
    mpcabi::heap::ServerHeap heap{heapName("syscall_refresh"), 2U * segmentBytes, segmentBytes, 2U};
    void* const inSegment0 = heap.malloc(10000U);
    auto* const message = static_cast<unsigned char*>(heap.malloc(10000U));
    EXPECT_EQ(heap.heap().segmentCount(), 2U);
    for (std::size_t index = 0U; index < messageBytes; ++index)
    {
        message[index] = static_cast<unsigned char>((index * 7U) & 0xFFU);
    }
    // Like a segment that the owner added after this process opened the heap and that no code here touched yet.
    EXPECT_TRUE(mpcabi::heap::detail::HeapTestAccess::forgetSegmentMapping(heap.heap(), 1U));
    using mpcabi::heap::detail::FaultAddressResolution;
    EXPECT_TRUE(mpcabi::heap::detail::probeFaultAddress(message) == FaultAddressResolution::NotMapped);

    SystemPipe pipe{};
    std::array<unsigned char, messageBytes> received{};
    const long long early = pipe.write(message, messageBytes);
    if (mpcabi::heap::detail::HeapTestAccess::faultBackendMode() == mpcabi::heap::detail::FaultBackendMode::Userfaultfd)
    {
        // Plain userfaultfd also serves the faults the kernel takes inside a system call.
        EXPECT_EQ(early, static_cast<long long>(messageBytes));
        EXPECT_EQ(pipe.read(received.data(), messageBytes), static_cast<long long>(messageBytes));
    }
    else
    {
        // The other backends see only faults of user-mode code: the system call fails and maps nothing.
        EXPECT_EQ(early, -1LL);
        EXPECT_EQ(pipe.error(), BadUserBufferError);
        EXPECT_TRUE(mpcabi::heap::detail::probeFaultAddress(message) == FaultAddressResolution::NotMapped);
    }

    EXPECT_TRUE(heap.heap().refresh());
    EXPECT_TRUE(mpcabi::heap::detail::probeFaultAddress(message) == FaultAddressResolution::AlreadyMapped);
    EXPECT_EQ(pipe.write(message, messageBytes), static_cast<long long>(messageBytes));
    received.fill(0U);
    EXPECT_EQ(pipe.read(received.data(), messageBytes), static_cast<long long>(messageBytes));
    EXPECT_TRUE(std::memcmp(received.data(), message, messageBytes) == 0);
    heap.free(message);
    heap.free(inSegment0);
}

TEST(SharedHeap, InvariantCheckerSurvivesAllocationStress)
{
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

namespace
{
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

    /// A pointer that no allocation returns, to see that a failing call stores NULL.
    void* notNull() noexcept
    {
        return mpcabi::detail::nonDereferenceableSentinel();
    }

    bool allZero(const void* const memory, const std::size_t bytes) noexcept
    {
        const auto* const data = static_cast<const unsigned char*>(memory);
        for (std::size_t index = 0U; index < bytes; ++index)
        {
            if (data[index] != 0U)
            {
                return false;
            }
        }
        return true;
    }
} // namespace

TEST(SharedHeapCApi, CreateAllocateFreeClose)
{
    const std::string name = heapName("capi");
    CHeapHandle heap{};
    EXPECT_EQ(mpcabi_heap_create(name.c_str(), 32768U, 8192U, 4U, nullptr, &heap.handle), mpcabi_status_ok);
    EXPECT_TRUE(heap.handle != nullptr);
    void* pointer = nullptr;
    EXPECT_EQ(mpcabi_heap_alloc(heap.handle, sizeof(int), &pointer), mpcabi_status_ok);
    auto* const value = static_cast<int*>(pointer);
    EXPECT_TRUE(value != nullptr);
    *value = 17;
    int contains = 0;
    EXPECT_EQ(mpcabi_heap_contains(heap.handle, value, &contains), mpcabi_status_ok);
    EXPECT_EQ(contains, 1);
    EXPECT_EQ(*value, 17);

    // A second owner of the name gets no handle.
    mpcabi_heap_handle* second = static_cast<mpcabi_heap_handle*>(notNull());
    EXPECT_EQ(mpcabi_heap_create(name.c_str(), 32768U, 8192U, 4U, nullptr, &second), mpcabi_status_os_error);
    EXPECT_TRUE(second == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_os_error);

    // Neither does an opener in this process, where the owner's window holds the base, nor one that asks for
    // another base.
    mpcabi_heap_options options;
    EXPECT_EQ(mpcabi_heap_options_init(&options, sizeof options), mpcabi_status_ok);
    std::uintptr_t base = 0U;
    EXPECT_EQ(mpcabi_heap_base_address(heap.handle, &base), mpcabi_status_ok);
    options.fixed_base_address = base + mpcabi_heap_base_alignment();
    EXPECT_EQ(mpcabi_heap_open(name.c_str(), &options, &second), mpcabi_status_protocol_mismatch);
    EXPECT_TRUE(second == nullptr);
    EXPECT_EQ(mpcabi_heap_open(name.c_str(), nullptr, &second), mpcabi_status_os_error);
    EXPECT_TRUE(second == nullptr);
    EXPECT_TRUE(mentions(mpcabi_last_error_message(), "shared heap window at "));

    EXPECT_EQ(mpcabi_heap_free(heap.handle, value), mpcabi_status_ok);
    EXPECT_EQ(mpcabi_heap_free(heap.handle, nullptr), mpcabi_status_ok);
    // free reports what it notices and changes nothing: a block that is free already, a pointer outside the heap.
    EXPECT_EQ(mpcabi_heap_free(heap.handle, value), mpcabi_status_invalid_argument);
    int outside = 0;
    EXPECT_EQ(mpcabi_heap_free(heap.handle, &outside), mpcabi_status_invalid_argument);
    EXPECT_EQ(mpcabi_heap_close(heap.handle), mpcabi_status_ok);
    heap.handle = nullptr;
}

TEST(SharedHeapCApi, MallocAndAllocAgree)
{
    CHeapHandle heap{};
    EXPECT_EQ(mpcabi_heap_create(heapName("capi_forms").c_str(), 32768U, 8192U, 4U, nullptr, &heap.handle),
              mpcabi_status_ok);
    void* allocated = nullptr;
    EXPECT_EQ(mpcabi_heap_alloc(heap.handle, 100U, &allocated), mpcabi_status_ok);
    void* const malloced = mpcabi_heap_malloc(heap.handle, 100U);
    void* zeroed = nullptr;
    EXPECT_EQ(mpcabi_heap_alloc_zeroed(heap.handle, 8U, 8U, &zeroed), mpcabi_status_ok);
    void* const calloced = mpcabi_heap_calloc(heap.handle, 8U, 8U);
    for (const void* const pointer : {allocated, malloced, zeroed, calloced})
    {
        EXPECT_TRUE(pointer != nullptr);
        EXPECT_EQ(mpcabi::detail::addressFromPointer(pointer) % mpcabi_heap_alignment(), 0U);
    }
    EXPECT_TRUE(allZero(zeroed, 64U) && allZero(calloced, 64U));

    // A failure gives the same status through the return value as through the last error, with the same message.
    void* failed = notNull();
    EXPECT_EQ(mpcabi_heap_alloc(heap.handle, 0U, &failed), mpcabi_status_invalid_argument);
    EXPECT_TRUE(failed == nullptr);
    const std::string allocMessage = mpcabi_last_error_message();
    mpcabi_last_error_clear();
    EXPECT_TRUE(mpcabi_heap_malloc(heap.handle, 0U) == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_invalid_argument);
    EXPECT_TRUE(allocMessage == mpcabi_last_error_message());
    failed = notNull();
    EXPECT_EQ(mpcabi_heap_alloc_zeroed(heap.handle, std::numeric_limits<std::size_t>::max(), 2U, &failed),
              mpcabi_status_invalid_argument);
    EXPECT_TRUE(failed == nullptr);
    mpcabi_last_error_clear();
    EXPECT_TRUE(mpcabi_heap_calloc(heap.handle, std::numeric_limits<std::size_t>::max(), 2U) == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_invalid_argument);

    for (void* const pointer : {allocated, malloced, zeroed, calloced})
    {
        EXPECT_EQ(mpcabi_heap_free(heap.handle, pointer), mpcabi_status_ok);
    }
}

TEST(SharedHeapCApi, ZeroAndOversizedAllocationsAreInvalidArguments)
{
    CHeapHandle heap{};
    EXPECT_EQ(mpcabi_heap_create(heapName("capi_sizes").c_str(), 32768U, 8192U, 4U, nullptr, &heap.handle),
              mpcabi_status_ok);
    std::size_t largest = 0U;
    EXPECT_EQ(mpcabi_heap_max_allocation_bytes(heap.handle, &largest), mpcabi_status_ok);
    void* pointer = nullptr;
    EXPECT_EQ(mpcabi_heap_alloc(heap.handle, largest, &pointer), mpcabi_status_ok);
    EXPECT_EQ(mpcabi_heap_free(heap.handle, pointer), mpcabi_status_ok);
    for (const std::size_t bytes : {std::size_t{0U}, largest + 1U, std::numeric_limits<std::size_t>::max()})
    {
        pointer = notNull();
        EXPECT_EQ(mpcabi_heap_alloc(heap.handle, bytes, &pointer), mpcabi_status_invalid_argument);
        EXPECT_TRUE(pointer == nullptr);
        mpcabi_last_error_clear();
        EXPECT_TRUE(mpcabi_heap_malloc(heap.handle, bytes) == nullptr);
        EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_invalid_argument);
        pointer = notNull();
        EXPECT_EQ(mpcabi_heap_alloc_zeroed(heap.handle, 1U, bytes, &pointer), mpcabi_status_invalid_argument);
        EXPECT_TRUE(pointer == nullptr);
    }
}

TEST(SharedHeapCApi, ExhaustionIsReported)
{
    CHeapHandle heap{};
    EXPECT_EQ(mpcabi_heap_create(heapName("capi_exhaust").c_str(), 8192U, 8192U, 1U, nullptr, &heap.handle),
              mpcabi_status_ok);
    // The only segment holds one block of 4096 bytes, not two.
    void* first = nullptr;
    EXPECT_EQ(mpcabi_heap_alloc(heap.handle, 4096U, &first), mpcabi_status_ok);
    void* second = notNull();
    EXPECT_EQ(mpcabi_heap_alloc(heap.handle, 4096U, &second), mpcabi_status_exhausted);
    EXPECT_TRUE(second == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_exhausted);
    EXPECT_TRUE(std::strlen(mpcabi_last_error_message()) > 0U);
    mpcabi_last_error_clear();
    EXPECT_TRUE(mpcabi_heap_malloc(heap.handle, 4096U) == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_exhausted);
    EXPECT_EQ(mpcabi_heap_free(heap.handle, first), mpcabi_status_ok);
}

TEST(SharedHeapCApi, SuccessDoesNotClearTheLastError)
{
    const std::string name = heapName("capi_keeps_error");
    CHeapHandle heap{};
    EXPECT_EQ(mpcabi_heap_create(name.c_str(), 0U, 8192U, 4U, nullptr, &heap.handle), mpcabi_status_invalid_argument);
    const std::string message = mpcabi_last_error_message();
    EXPECT_FALSE(message.empty());

    mpcabi_heap_options options;
    EXPECT_EQ(mpcabi_heap_options_init(&options, sizeof options), mpcabi_status_ok);
    EXPECT_EQ(mpcabi_heap_create(name.c_str(), 32768U, 8192U, 4U, &options, &heap.handle), mpcabi_status_ok);
    void* pointer = nullptr;
    EXPECT_EQ(mpcabi_heap_alloc(heap.handle, 64U, &pointer), mpcabi_status_ok);
    void* const zeroed = mpcabi_heap_calloc(heap.handle, 2U, 8U);
    EXPECT_TRUE(zeroed != nullptr);
    int contains = 0;
    EXPECT_EQ(mpcabi_heap_contains(heap.handle, pointer, &contains), mpcabi_status_ok);
    EXPECT_EQ(mpcabi_heap_refresh(heap.handle), mpcabi_status_ok);
    EXPECT_EQ(mpcabi_heap_free(heap.handle, zeroed), mpcabi_status_ok);
    EXPECT_EQ(mpcabi_heap_free(heap.handle, pointer), mpcabi_status_ok);
    EXPECT_EQ(mpcabi_heap_close(heap.handle), mpcabi_status_ok);
    heap.handle = nullptr;

    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_invalid_argument);
    EXPECT_TRUE(message == mpcabi_last_error_message());
}

TEST(SharedHeapCApi, RefreshMapsEverySegment)
{
    constexpr std::size_t segmentBytes = 8192U;
    constexpr std::size_t reservedBytes = 4U * segmentBytes;
    const std::string name = heapName("capi_refresh");
    mpcabi::heap::ServerHeap owner{name, reservedBytes, segmentBytes, 4U};
    const std::uintptr_t ownerBase = mpcabi::detail::addressFromPointer(owner.heap().fixedBaseAddress());

    // In the owner's process the owner's window holds the base: the opener maps the heap at another base, published
    // for it, and keeps it once the owner's base is back.
    void* const published = mpcabi::test::freeHighBase(reservedBytes);
    EXPECT_TRUE(published != nullptr);
    mpcabi::heap::detail::HeapControlBlock& control = mpcabi::heap::detail::HeapTestAccess::control(owner.heap());
    control.fixedBaseAddress = static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(published));
    CHeapHandle opener{};
    const mpcabi_status opened = mpcabi_heap_open(name.c_str(), nullptr, &opener.handle);
    control.fixedBaseAddress = static_cast<std::uint64_t>(ownerBase);
    EXPECT_EQ(opened, mpcabi_status_ok);

    // The owner adds segments 1 and 2 after the open.
    std::vector<int*> blocks{};
    for (const int value : {10, 11, 12})
    {
        auto* const block = static_cast<int*>(owner.malloc(6000U));
        EXPECT_TRUE(block != nullptr);
        *block = value;
        blocks.push_back(block);
    }
    EXPECT_EQ(owner.heap().segmentCount(), 3U);
    const auto inOpener = [&](const int* const block)
    {
        return mpcabi::detail::pointerFromAddress<const void>(mpcabi::detail::addressFromPointer(published) +
                                                              (mpcabi::detail::addressFromPointer(block) - ownerBase));
    };
    using mpcabi::heap::detail::FaultAddressResolution;
    using mpcabi::heap::detail::probeFaultAddress;
    EXPECT_TRUE(probeFaultAddress(inOpener(blocks[1U])) == FaultAddressResolution::NotMapped);
    EXPECT_TRUE(probeFaultAddress(inOpener(blocks[2U])) == FaultAddressResolution::NotMapped);

    EXPECT_EQ(mpcabi_heap_refresh(opener.handle), mpcabi_status_ok);
    for (std::size_t index = 0U; index < blocks.size(); ++index)
    {
        EXPECT_TRUE(probeFaultAddress(inOpener(blocks[index])) == FaultAddressResolution::AlreadyMapped);
        EXPECT_EQ(*static_cast<const volatile int*>(inOpener(blocks[index])), 10 + static_cast<int>(index));
    }
    EXPECT_EQ(mpcabi_heap_close(opener.handle), mpcabi_status_ok);
    opener.handle = nullptr;
    for (int* const block : blocks)
    {
        owner.free(block);
    }
}

TEST(SharedHeapCApi, ClosingTheOwnerRemovesTheNames)
{
    const std::string name = heapName("capi_close_owner");
    CHeapHandle owner{};
    EXPECT_EQ(mpcabi_heap_create(name.c_str(), 32768U, 8192U, 4U, nullptr, &owner.handle), mpcabi_status_ok);
    void* pointer = nullptr;
    EXPECT_EQ(mpcabi_heap_alloc(owner.handle, 64U, &pointer), mpcabi_status_ok);
    EXPECT_EQ(mpcabi_heap_close(owner.handle), mpcabi_status_ok);
    owner.handle = nullptr;

    // No process holds the heap any more: an open fails naming its control object, and no object is left.
    mpcabi_heap_handle* opener = static_cast<mpcabi_heap_handle*>(notNull());
    EXPECT_EQ(mpcabi_heap_open(name.c_str(), nullptr, &opener), mpcabi_status_os_error);
    EXPECT_TRUE(opener == nullptr);
    EXPECT_TRUE(mentions(mpcabi_last_error_message(), name + ".heap.control"));
    EXPECT_TRUE(sharedObjectIsGone(name + ".heap.control"));
    EXPECT_TRUE(sharedObjectIsGone(name + ".heap.segment.0"));
}

TEST(SharedHeapCApi, QueriesTakeConstHandles)
{
    CHeapHandle heap{};
    EXPECT_EQ(mpcabi_heap_create(heapName("capi_queries").c_str(), 32768U, 8192U, 4U, nullptr, &heap.handle),
              mpcabi_status_ok);
    void* pointer = nullptr;
    EXPECT_EQ(mpcabi_heap_alloc(heap.handle, 64U, &pointer), mpcabi_status_ok);
    const mpcabi_heap_handle* const view = heap.handle;

    int flag = 0;
    EXPECT_EQ(mpcabi_heap_contains(view, pointer, &flag), mpcabi_status_ok);
    EXPECT_EQ(flag, 1);
    const int local = 0;
    EXPECT_EQ(mpcabi_heap_contains(view, &local, &flag), mpcabi_status_ok);
    EXPECT_EQ(flag, 0);
    EXPECT_EQ(mpcabi_heap_is_owner(view, &flag), mpcabi_status_ok);
    EXPECT_EQ(flag, 1);
    std::uintptr_t base = 0U;
    EXPECT_EQ(mpcabi_heap_base_address(view, &base), mpcabi_status_ok);
    EXPECT_TRUE((base != 0U) && ((base % mpcabi_heap_base_alignment()) == 0U));
    EXPECT_TRUE((mpcabi::detail::addressFromPointer(pointer) > base) &&
                (mpcabi::detail::addressFromPointer(pointer) < (base + 8192U)));
    std::size_t value = 0U;
    EXPECT_EQ(mpcabi_heap_reserved_bytes(view, &value), mpcabi_status_ok);
    EXPECT_EQ(value, 32768U);
    EXPECT_EQ(mpcabi_heap_segment_bytes(view, &value), mpcabi_status_ok);
    EXPECT_EQ(value, 8192U);
    EXPECT_EQ(mpcabi_heap_segment_count(view, &value), mpcabi_status_ok);
    EXPECT_EQ(value, 1U);
    EXPECT_EQ(mpcabi_heap_segment_capacity(view, &value), mpcabi_status_ok);
    EXPECT_EQ(value, 4U);
    EXPECT_EQ(mpcabi_heap_max_allocation_bytes(view, &value), mpcabi_status_ok);
    EXPECT_EQ(value, 8192U - 688U);

    // A NULL out-parameter with a valid handle.
    EXPECT_EQ(mpcabi_heap_contains(view, pointer, nullptr), mpcabi_status_invalid_argument);
    EXPECT_EQ(mpcabi_heap_is_owner(view, nullptr), mpcabi_status_invalid_argument);
    EXPECT_EQ(mpcabi_heap_base_address(view, nullptr), mpcabi_status_invalid_argument);
    EXPECT_EQ(mpcabi_heap_reserved_bytes(view, nullptr), mpcabi_status_invalid_argument);
    EXPECT_EQ(mpcabi_heap_segment_bytes(view, nullptr), mpcabi_status_invalid_argument);
    EXPECT_EQ(mpcabi_heap_segment_count(view, nullptr), mpcabi_status_invalid_argument);
    EXPECT_EQ(mpcabi_heap_segment_capacity(view, nullptr), mpcabi_status_invalid_argument);
    EXPECT_EQ(mpcabi_heap_max_allocation_bytes(view, nullptr), mpcabi_status_invalid_argument);
    EXPECT_EQ(mpcabi_heap_alloc(heap.handle, 64U, nullptr), mpcabi_status_invalid_argument);
    EXPECT_EQ(mpcabi_heap_alloc_zeroed(heap.handle, 1U, 64U, nullptr), mpcabi_status_invalid_argument);
    EXPECT_EQ(mpcabi_heap_free(heap.handle, pointer), mpcabi_status_ok);
}

TEST(SharedHeapCApi, OptionsWithALargerStructAreAccepted)
{
    // The options of a newer mpcabi: this structure, then fields this library does not know.
    struct NewerOptions final
    {
        mpcabi_heap_options known;
        std::array<std::uint64_t, 3U> added;
    };
    NewerOptions newer{};
    std::memset(&newer, 0xFF, sizeof newer);
    EXPECT_EQ(mpcabi_heap_options_init(&newer.known, sizeof newer), mpcabi_status_ok);
    EXPECT_EQ(newer.known.struct_size, sizeof newer);
    EXPECT_TRUE((newer.added[0U] == 0U) && (newer.added[1U] == 0U) && (newer.added[2U] == 0U));

    CHeapHandle heap{};
    EXPECT_EQ(mpcabi_heap_create(heapName("capi_newer_options").c_str(), 32768U, 8192U, 4U, &newer.known, &heap.handle),
              mpcabi_status_ok);
    int isOwner = 0;
    EXPECT_EQ(mpcabi_heap_is_owner(heap.handle, &isOwner), mpcabi_status_ok);
    EXPECT_EQ(isOwner, 1);

    // An option this library does not know, set to something other than its default.
    newer.added[1U] = 1U;
    mpcabi_heap_handle* other = static_cast<mpcabi_heap_handle*>(notNull());
    EXPECT_EQ(mpcabi_heap_create(heapName("capi_newer_options_set").c_str(), 32768U, 8192U, 4U, &newer.known, &other),
              mpcabi_status_invalid_argument);
    EXPECT_TRUE(other == nullptr);
}

TEST(SharedHeap, ServerHeapUnlinksControlAndSegmentsOnDestruction)
{
    const std::string name = heapName("server_owner_cleanup");
    {
        mpcabi::heap::ServerHeap heap{name, 32768U, 8192U, 4U};
        void* const pointer = heap.malloc(64U);
        EXPECT_TRUE(pointer != nullptr);
        heap.free(pointer);
    }
    EXPECT_THROW((mpcabi::heap::ClientHeap{name}), mpcabi::heap::HeapError);
    // The owner held the only handles, so on Windows the objects are gone as well.
    EXPECT_THROW(mpcabi::os::SharedMemory::openExisting(name + ".heap.control"), mpcabi::os::Error);
    EXPECT_THROW(mpcabi::os::SharedMemory::openExisting(name + ".heap.segment.0"), mpcabi::os::Error);
}

TEST(SharedHeap, ServerHeapRejectsDuplicateOwnerWhileExistingOwnerIsAlive)
{
    const std::string name = heapName("duplicate_owner");
    mpcabi::heap::ServerHeap owner{name, 32768U, 8192U, 4U};
    bool rejected = false;
    try
    {
        const mpcabi::heap::ServerHeap duplicate{name, 32768U, 8192U, 4U};
    }
    catch (const mpcabi::heap::HeapError& error)
    {
        // The message names the object whose name is taken, and why it can be.
        rejected = (error.code() == mpcabi::detail::LastErrorCode::OsError) &&
                   (std::strstr(error.what(), (name + ".heap.control").c_str()) != nullptr) &&
                   (std::strstr(error.what(), ("another owner has heap " + name).c_str()) != nullptr);
    }
    EXPECT_TRUE(rejected);
}

TEST(SharedHeap, MoveAssignmentClosesTheReplacedHeapFirst)
{
    constexpr std::size_t reservedBytes = 32768U;
    constexpr std::size_t segmentBytes = 8192U;
    const std::string replacedName = heapName("move_replaced");
    const std::string movedName = heapName("move_moved");
    const std::size_t initialCount = mpcabi::heap::detail::registeredFaultMappedHeapCount();
    // The replaced heaps take a base the system does not hand out, so no mapping it places fills the released window.
    void* const highBase = mpcabi::test::freeHighBase(reservedBytes);
    EXPECT_TRUE(highBase != nullptr);

    mpcabi::heap::SharedHeap heap = mpcabi::test::ownedHeap(replacedName, reservedBytes, segmentBytes, 4U, highBase);
    // Two segments, so the owner has more than one segment name to remove.
    EXPECT_TRUE(heap.malloc(6000U) != nullptr);
    EXPECT_TRUE(heap.malloc(6000U) != nullptr);
    EXPECT_EQ(heap.segmentCount(), 2U);
    void* const replacedBase = heap.fixedBaseAddress();

    mpcabi::heap::SharedHeap other = mpcabi::test::ownedHeap(movedName, reservedBytes, segmentBytes, 4U);
    void* const movedBase = other.fixedBaseAddress();
    auto* const value = static_cast<int*>(other.malloc(sizeof(int)));
    *value = 31;
    EXPECT_EQ(mpcabi::heap::detail::registeredFaultMappedHeapCount(), initialCount + 2U);

    heap = std::move(other);

    // The replaced heap is closed: its registration ended, its names are gone and its window is released.
    EXPECT_EQ(mpcabi::heap::detail::registeredFaultMappedHeapCount(), initialCount + 1U);
    EXPECT_TRUE(sharedObjectIsGone(replacedName + ".heap.control"));
    EXPECT_TRUE(sharedObjectIsGone(replacedName + ".heap.segment.0"));
    EXPECT_TRUE(sharedObjectIsGone(replacedName + ".heap.segment.1"));
    EXPECT_TRUE(mpcabi::test::rangeIsFree(replacedBase, reservedBytes));

    // The moved-in heap works, and the moved-from handle is empty.
    EXPECT_TRUE(heap.valid());
    EXPECT_TRUE(std::string{heap.name()} == movedName);
    EXPECT_TRUE(heap.fixedBaseAddress() == movedBase);
    EXPECT_EQ(*value, 31);
    void* const pointer = heap.malloc(64U);
    EXPECT_TRUE(heap.contains(pointer));
    heap.free(pointer);
    heap.free(value);
    EXPECT_TRUE(heap.checkInvariants());
    EXPECT_FALSE(other.valid()); // NOLINT(bugprone-use-after-move): the moved-from state is tested
    EXPECT_TRUE(other.fixedBaseAddress() == nullptr);
    EXPECT_TRUE(std::string{other.name()}.empty());

    // ServerHeap's move assignment closes its heap the same way.
    mpcabi::heap::ServerHeap server{heapName("move_server_replaced"), reservedBytes, segmentBytes, 4U,
                                    mpcabi::test::atBase(highBase)};
    const std::string serverName = server.heap().name();
    void* const serverBase = server.heap().fixedBaseAddress();
    server = mpcabi::heap::ServerHeap{heapName("move_server_moved"), reservedBytes, segmentBytes, 4U};
    EXPECT_TRUE(sharedObjectIsGone(serverName + ".heap.control"));
    EXPECT_TRUE(sharedObjectIsGone(serverName + ".heap.segment.0"));
    EXPECT_TRUE(mpcabi::test::rangeIsFree(serverBase, reservedBytes));
    void* const serverPointer = server.malloc(64U);
    EXPECT_TRUE(server.heap().contains(serverPointer));
    server.free(serverPointer);
}

TEST(SharedHeap, ValidatesArgumentsBeforeReserving)
{
    struct Arguments final
    {
        std::size_t reservedBytes;
        std::size_t segmentBytes;
        std::size_t maxSegments;
    };
    const std::size_t pageBytes = hostPageBytes();
    const std::array<Arguments, 6U> invalid{{{0U, 8192U, 4U},
                                             {32768U + 1U, 8192U, 4U},
                                             {32768U, pageBytes + 1U, 4U},
                                             {32768U, 8192U, 0U},
                                             {32768U, 8192U, 2U},
                                             {8192U, 16384U, 1U}}};
    const std::string name = heapName("validate_arguments");
    const std::size_t initialCount = mpcabi::heap::detail::registeredFaultMappedHeapCount();
    for (const Arguments& arguments : invalid)
    {
        EXPECT_TRUE(rejectsAsInvalidArgument(
            [&]()
            {
                const mpcabi::heap::ServerHeap server{name, arguments.reservedBytes, arguments.segmentBytes,
                                                      arguments.maxSegments};
            }));
        // Before, the C handle reserved its window first, and a size of 0 came back as os_error.
        mpcabi_heap_handle* handle = nullptr;
        EXPECT_EQ(mpcabi_heap_create(name.c_str(), arguments.reservedBytes, arguments.segmentBytes,
                                     arguments.maxSegments, nullptr, &handle),
                  mpcabi_status_invalid_argument);
        EXPECT_TRUE(handle == nullptr);
    }
    for (const char* const badName : {"", "bad/name", "bad name"})
    {
        EXPECT_TRUE(rejectsWith(mpcabi::detail::LastErrorCode::InvalidName,
                                [badName]() { const mpcabi::heap::ServerHeap server{badName, 32768U, 8192U, 4U}; }));
    }
    EXPECT_EQ(mpcabi::heap::detail::registeredFaultMappedHeapCount(), initialCount);

    // At a base another heap's window holds, valid arguments fail on the reservation. Invalid ones still fail their
    // own check, so the checks run before anything is reserved.
    const mpcabi::heap::ServerHeap owner{heapName("validate_taken_base"), 32768U, 8192U, 4U};
    void* const takenBase = owner.heap().fixedBaseAddress();
    bool addressUnavailable = false;
    try
    {
        const mpcabi::heap::ServerHeap server{name, 32768U, 8192U, 4U, mpcabi::test::atBase(takenBase)};
    }
    catch (const mpcabi::heap::HeapError& error)
    {
        addressUnavailable = mpcabi::test::isWindowConflict(error);
    }
    EXPECT_TRUE(addressUnavailable);
    for (const Arguments& arguments : invalid)
    {
        EXPECT_TRUE(rejectsAsInvalidArgument(
            [&]()
            {
                const mpcabi::heap::ServerHeap server{name, arguments.reservedBytes, arguments.segmentBytes,
                                                      arguments.maxSegments, mpcabi::test::atBase(takenBase)};
            }));
    }
    EXPECT_TRUE(rejectsWith(
        mpcabi::detail::LastErrorCode::InvalidName, [takenBase]()
        { const mpcabi::heap::ServerHeap server{"bad/name", 32768U, 8192U, 4U, mpcabi::test::atBase(takenBase)}; }));
    // A base that is not a multiple of the base alignment.
    void* const misaligned = static_cast<unsigned char*>(takenBase) + 1U;
    EXPECT_TRUE(rejectsAsInvalidArgument(
        [&]() { const mpcabi::heap::ServerHeap server{name, 32768U, 8192U, 4U, mpcabi::test::atBase(misaligned)}; }));
    EXPECT_EQ(mpcabi::heap::detail::registeredFaultMappedHeapCount(), initialCount + 1U);
}

TEST(SharedHeap, ClientHeapOpensAtThePublishedBase)
{
    constexpr std::size_t reservedBytes = 32768U;
    constexpr std::size_t segmentBytes = 8192U;
    const std::string name = heapName("client_published_base");
    mpcabi::heap::ServerHeap owner{name, reservedBytes, segmentBytes, 4U};
    const std::uintptr_t ownerBase = mpcabi::detail::addressFromPointer(owner.heap().fixedBaseAddress());
    auto* const value = static_cast<int*>(owner.malloc(sizeof(int)));
    *value = 4242;
    const std::uintptr_t valueOffset = mpcabi::detail::addressFromPointer(value) - ownerBase;

    // In the owner's process the owner's window holds the base. The test publishes another base, free a moment ago:
    // the ClientHeap must reserve its window there and map the owner's segments into it.
    void* const published = mpcabi::test::freeHighBase(reservedBytes);
    EXPECT_TRUE(published != nullptr);
    mpcabi::heap::detail::HeapControlBlock& control = mpcabi::heap::detail::HeapTestAccess::control(owner.heap());
    control.fixedBaseAddress = static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(published));
    {
        mpcabi::heap::ClientHeap client{name};
        // The client read the geometry once, when it opened: putting the owner's base back changes nothing for it.
        control.fixedBaseAddress = static_cast<std::uint64_t>(ownerBase);
        EXPECT_TRUE(client.heap().fixedBaseAddress() == published);
        EXPECT_EQ(client.heap().reservedBytes(), reservedBytes);
        EXPECT_FALSE(client.heap().ownsStorage());

        // The owner's allocation lies at the same offset from the published base.
        const std::uintptr_t seenAddress = mpcabi::detail::addressFromPointer(published) + valueOffset;
        EXPECT_EQ(*mpcabi::detail::pointerFromAddress<const volatile int>(seenAddress), 4242);
        EXPECT_TRUE(client.heap().contains(mpcabi::detail::pointerFromAddress<const void>(seenAddress)));

        // And the client's allocation lies at the same offset from the owner's base.
        auto* const clientValue = static_cast<int*>(client.malloc(sizeof(int)));
        *clientValue = 77;
        const std::uintptr_t clientOffset =
            mpcabi::detail::addressFromPointer(clientValue) - mpcabi::detail::addressFromPointer(published);
        EXPECT_TRUE(owner.heap().contains(mpcabi::detail::pointerFromAddress<const void>(ownerBase + clientOffset)));
        EXPECT_EQ(*mpcabi::detail::pointerFromAddress<const volatile int>(ownerBase + clientOffset), 77);
        client.free(clientValue);
    }
    control.fixedBaseAddress = static_cast<std::uint64_t>(ownerBase);
    owner.free(value);
    EXPECT_TRUE(owner.heap().checkInvariants());
}

TEST(SharedHeap, CreationPublishesInitialSegmentBeforeRawPointerCapability)
{
    constexpr std::size_t reservedBytes = 16384U;
    constexpr std::size_t segmentBytes = 8192U;
    const std::string name = heapName("initial_segment_ready");
    mpcabi::heap::ServerHeap serverHeap{name, reservedBytes, segmentBytes, 2U};

    EXPECT_EQ(serverHeap.heap().segmentCount(), 1U);
    EXPECT_TRUE(serverHeap.heap().valid());
    const mpcabi::heap::detail::HeapControlBlock& control =
        mpcabi::heap::detail::HeapTestAccess::control(serverHeap.heap());
    EXPECT_TRUE(control.fixedBaseAddress ==
                static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(serverHeap.heap().fixedBaseAddress())));
    EXPECT_EQ(control.reservedBytes, reservedBytes);
    // An opener gets past the published state, the geometry and the expected base, and fails only on the owner's
    // window in this process.
    bool reachedTheReservation = false;
    try
    {
        const mpcabi::heap::ClientHeap client{name, mpcabi::test::atBase(serverHeap.heap().fixedBaseAddress())};
    }
    catch (const mpcabi::heap::HeapError& error)
    {
        reachedTheReservation = mpcabi::test::isWindowConflict(error);
    }
    EXPECT_TRUE(reachedTheReservation);
}

TEST(SharedHeap, DirectDoubleFreeDoesNotCorruptAllocator)
{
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
    constexpr std::size_t SegmentBytes = std::size_t{2U} * 1024U * 1024U;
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

TEST(SharedHeap, RejectsHeapNamesWhoseDerivedObjectNamesDoNotFit)
{
    // MPCABI_MAX_OBJECT_NAME_BYTES - 1 characters fit, although the names of the heap's objects are longer.
    const std::string limit = "1 to " + std::to_string(mpcabi::heap::MaxHeapNameLength) + " characters";
    const std::string base = heapName("long_name");
    const std::string tooLong = base + std::string(mpcabi::heap::MaxHeapNameLength + 1U - base.size(), 'x');
    bool rejected = false;
    try
    {
        mpcabi::heap::ServerHeap heap{tooLong, 32768U, 8192U, 4U};
    }
    catch (const mpcabi::heap::HeapError& error)
    {
        rejected = (error.code() == mpcabi::detail::LastErrorCode::InvalidName) &&
                   (std::strstr(error.what(), limit.c_str()) != nullptr);
    }
    EXPECT_TRUE(rejected);

    mpcabi_heap_handle* handle = nullptr;
    EXPECT_EQ(mpcabi_heap_create(tooLong.c_str(), 32768U, 8192U, 4U, nullptr, &handle), mpcabi_status_invalid_name);
    EXPECT_TRUE(handle == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_invalid_name);
    EXPECT_TRUE(std::strstr(mpcabi_last_error_message(), limit.c_str()) != nullptr);

    const std::string longest = base + std::string(mpcabi::heap::MaxHeapNameLength - base.size(), 'y');
    mpcabi::heap::ServerHeap heap{longest, 65536U, 8192U, 8U};
    std::vector<void*> pointers{};
    pointers.reserve(8U);
    for (std::size_t index = 0U; index < 8U; ++index)
    {
        pointers.push_back(heap.malloc(6000U));
    }
    EXPECT_EQ(heap.heap().segmentCount(), 8U);
    EXPECT_TRUE(std::string{heap.heap().name()} == longest);
    for (void* const pointer : pointers)
    {
        heap.free(pointer);
    }
}

TEST(SharedHeapApi, MallocNeverThrows)
{
    static_assert(noexcept(std::declval<mpcabi::heap::SharedHeap&>().malloc(1U)), "SharedHeap::malloc is noexcept");
    static_assert(noexcept(std::declval<mpcabi::heap::SharedHeap&>().calloc(1U, 1U)), "SharedHeap::calloc is noexcept");
    static_assert(noexcept(std::declval<mpcabi::heap::ServerHeap&>().malloc(1U)), "ServerHeap::malloc is noexcept");
    static_assert(noexcept(std::declval<mpcabi::heap::ServerHeap&>().calloc(1U, 1U)), "ServerHeap::calloc is noexcept");
    static_assert(noexcept(std::declval<mpcabi::heap::ClientHeap&>().malloc(1U)), "ClientHeap::malloc is noexcept");
    static_assert(noexcept(std::declval<mpcabi::heap::ClientHeap&>().calloc(1U, 1U)), "ClientHeap::calloc is noexcept");
    using Code = mpcabi::detail::LastErrorCode;

    // Every kind of failure is a null pointer with its code; a throw would end the process.
    mpcabi::heap::SharedHeap empty{};
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(empty.malloc(64U), Code::InvalidArgument));
    constexpr std::size_t segmentBytes = 16384U;
    mpcabi::heap::ServerHeap heap{heapName("never_throws"), 2U * segmentBytes, segmentBytes, 2U};
    const std::size_t largest = heap.heap().maxAllocationBytes();
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(heap.malloc(0U), Code::InvalidArgument));
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(heap.malloc(std::numeric_limits<std::size_t>::max()), Code::InvalidArgument));
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(heap.calloc(std::numeric_limits<std::size_t>::max(), 2U), Code::InvalidArgument));
    // Both segments full: no room, and no room for a third segment.
    void* const first = heap.malloc(largest);
    void* const second = heap.malloc(largest);
    EXPECT_TRUE((first != nullptr) && (second != nullptr));
    EXPECT_EQ(heap.heap().segmentCount(), 2U);
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(heap.malloc(64U), Code::Exhausted));
    // A segment this process can no longer map: its name is gone (POSIX), or its last section handle (Windows).
    EXPECT_TRUE(mpcabi::heap::detail::HeapTestAccess::destroySegmentForTest(heap.heap(), 1U));
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(heap.malloc(64U), Code::OsError));

    // A segment the owner cannot add, because another object holds its name: the growth path fails inside.
    const std::string blockedName = heapName("never_throws_blocked");
    const mpcabi::os::SharedMemory squatter =
        mpcabi::os::SharedMemory::createNew(blockedName + ".heap.segment.1", 4096U);
    mpcabi::heap::ServerHeap blocked{blockedName, 2U * segmentBytes, segmentBytes, 2U};
    void* const filled = blocked.malloc(largest);
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(blocked.malloc(largest), Code::OsError));
    EXPECT_TRUE(mentions(mpcabi::detail::lastErrorMessage(), blockedName + ".heap.segment.1"));
    blocked.free(filled);
    EXPECT_TRUE(blocked.heap().checkInvariants());

    // Metadata that fails validation retires the heap: ProtocolMismatch, then Abandoned.
    mpcabi::heap::ServerHeap broken{heapName("never_throws_broken"), segmentBytes, segmentBytes, 1U};
    mpcabi::heap::detail::SegmentHeader& header =
        *static_cast<mpcabi::heap::detail::SegmentHeader*>(broken.heap().fixedBaseAddress());
    const std::uint64_t magic = header.magic;
    header.magic = 0U;
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(broken.malloc(64U), Code::ProtocolMismatch));
    header.magic = magic;
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(broken.calloc(2U, 8U), Code::Abandoned));
}

TEST(SharedHeapApi, SuccessDoesNotClearTheLastError)
{
    mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::Timeout, "an earlier failure");
    constexpr std::size_t segmentBytes = 16384U;
    mpcabi::heap::ServerHeap heap{heapName("keeps_last_error"), 2U * segmentBytes, segmentBytes, 2U};
    void* const zeroed = heap.calloc(4U, 16U);
    // Segment 0 holds the zeroed block, so the largest allocation adds a segment.
    void* const largest = heap.malloc(heap.heap().maxAllocationBytes());
    EXPECT_TRUE((zeroed != nullptr) && (largest != nullptr));
    EXPECT_EQ(heap.heap().segmentCount(), 2U);
    EXPECT_TRUE(heap.refresh());
    heap.free(largest);
    heap.free(zeroed);
    heap.free(nullptr);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::Timeout);
    EXPECT_TRUE(std::string{mpcabi::detail::lastErrorMessage()} == "an earlier failure");
}

TEST(SharedHeapApi, MaxAllocationBytesFitsAndOneMoreDoesNot)
{
    constexpr std::size_t segmentBytes = 16384U;
    mpcabi::heap::ServerHeap heap{heapName("max_allocation"), 4U * segmentBytes, segmentBytes, 4U};
    const std::size_t largest = heap.heap().maxAllocationBytes();
    EXPECT_EQ(largest, segmentBytes - mpcabi::heap::FirstBlockOffset - sizeof(mpcabi::heap::detail::BlockHeader));
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(heap.malloc(largest + 1U), mpcabi::detail::LastErrorCode::InvalidArgument));
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(failedWith(heap.calloc(1U, largest + 1U), mpcabi::detail::LastErrorCode::InvalidArgument));

    // The largest allocation fills an empty segment: segment 0, then one the owner adds.
    const std::uintptr_t base = mpcabi::detail::addressFromPointer(heap.heap().fixedBaseAddress());
    const std::uintptr_t firstPayload = mpcabi::heap::FirstBlockOffset + sizeof(mpcabi::heap::detail::BlockHeader);
    void* const first = heap.malloc(largest);
    void* const second = heap.calloc(1U, largest);
    EXPECT_TRUE(mpcabi::detail::addressFromPointer(first) == (base + firstPayload));
    EXPECT_TRUE(mpcabi::detail::addressFromPointer(second) == (base + segmentBytes + firstPayload));
    EXPECT_EQ(heap.heap().segmentCount(), 2U);
    heap.free(first);
    heap.free(second);
    EXPECT_TRUE(heap.heap().checkInvariants());

    // As many segments as the window holds, which may be fewer than maxSegments.
    EXPECT_EQ(heap.heap().segmentCapacity(), 4U);
    const mpcabi::heap::ServerHeap narrow{heapName("max_allocation_narrow"), 4U * segmentBytes, segmentBytes, 8U};
    EXPECT_EQ(narrow.heap().segmentCapacity(), 4U);
}

TEST(SharedHeapApi, FreeOutsideTheHeapSetsInvalidArgument)
{
    constexpr std::size_t segmentBytes = 16384U;
    mpcabi::heap::ServerHeap heap{heapName("free_outside"), 4U * segmentBytes, segmentBytes, 4U};
    void* const block = heap.malloc(64U);
    int local = 0;
    mpcabi::detail::clearLastError();
    heap.free(&local);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::InvalidArgument);
    // Inside the window, in a segment the owner has not added.
    mpcabi::detail::clearLastError();
    heap.free(static_cast<unsigned char*>(heap.heap().fixedBaseAddress()) + (2U * segmentBytes) + 64U);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::InvalidArgument);
    mpcabi::heap::SharedHeap empty{};
    mpcabi::detail::clearLastError();
    empty.free(block);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::InvalidArgument);

    // Nothing changed, and the block frees normally.
    EXPECT_TRUE(heap.heap().checkInvariants());
    mpcabi::detail::clearLastError();
    heap.free(block);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::None);
}

TEST(SharedHeapApi, ConstructorsThrowHeapErrorOnly)
{
    const std::string name = heapName("heap_error_only");
    const mpcabi::heap::ServerHeap owner{name, 32768U, 8192U, 4U};
    void* const ownerBase = owner.heap().fixedBaseAddress();

    // The name is in use: the message names the object.
    const auto duplicate = heapErrorOf([&]() { const mpcabi::heap::ServerHeap heap{name, 32768U, 8192U, 4U}; });
    EXPECT_TRUE(duplicate.first == mpcabi::detail::LastErrorCode::OsError);
    EXPECT_TRUE(mentions(duplicate.second, name + ".heap.control"));

    // The base address is taken, by another heap's window here.
    const auto taken = heapErrorOf(
        [&]()
        {
            const mpcabi::heap::ServerHeap heap{heapName("heap_error_only_base"), 32768U, 8192U, 4U,
                                                mpcabi::test::atBase(ownerBase)};
        });
    EXPECT_TRUE(taken.first == mpcabi::detail::LastErrorCode::OsError);
    EXPECT_TRUE(mentions(taken.second, "shared heap window at "));

    // No heap has the name.
    const std::string missingName = heapName("heap_error_only_missing");
    const auto missing = heapErrorOf([&]() { const mpcabi::heap::ClientHeap heap{missingName}; });
    EXPECT_TRUE(missing.first == mpcabi::detail::LastErrorCode::OsError);
    EXPECT_TRUE(mentions(missing.second, missingName + ".heap.control"));

    // The owner's base, taken by the owner's window in this process.
    const auto ownBase = heapErrorOf([&]() { const mpcabi::heap::ClientHeap heap{name}; });
    EXPECT_TRUE(ownBase.first == mpcabi::detail::LastErrorCode::OsError);
    EXPECT_TRUE(mentions(ownBase.second, "shared heap window at "));
}

TEST(SharedHeapNames, InvalidNamesReportInvalidName)
{
    const std::string limit = "1 to " + std::to_string(mpcabi::heap::MaxHeapNameLength) + " characters";
    const std::size_t registered = mpcabi::heap::detail::registeredFaultMappedHeapCount();
    for (const std::string& badName :
         {std::string{}, std::string{"bad/name"}, std::string{"bad name"}, std::string{"bad\\name"},
          std::string(mpcabi::heap::MaxHeapNameLength + 1U, 'n')})
    {
        const auto created = heapErrorOf([&]() { const mpcabi::heap::ServerHeap heap{badName, 32768U, 8192U, 4U}; });
        EXPECT_TRUE(created.first == mpcabi::detail::LastErrorCode::InvalidName);
        EXPECT_TRUE(mentions(created.second, limit));
        const auto opened = heapErrorOf([&]() { const mpcabi::heap::ClientHeap heap{badName}; });
        EXPECT_TRUE(opened.first == mpcabi::detail::LastErrorCode::InvalidName);
        EXPECT_TRUE(mentions(opened.second, limit));

        mpcabi_heap_handle* handle = nullptr;
        EXPECT_EQ(mpcabi_heap_create(badName.c_str(), 32768U, 8192U, 4U, nullptr, &handle), mpcabi_status_invalid_name);
        EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_invalid_name);
        EXPECT_EQ(mpcabi_heap_open(badName.c_str(), nullptr, &handle), mpcabi_status_invalid_name);
        EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_invalid_name);
        EXPECT_TRUE(handle == nullptr);
    }
    // No name at all is an argument error.
    const auto missing = heapErrorOf(
        []() { const mpcabi::heap::ServerHeap heap{static_cast<const char*>(nullptr), 32768U, 8192U, 4U}; });
    EXPECT_TRUE(missing.first == mpcabi::detail::LastErrorCode::InvalidArgument);
    EXPECT_EQ(mpcabi::heap::detail::registeredFaultMappedHeapCount(), registered);
}

TEST(SharedHeapOptions, CreatesAtTheRequestedBase)
{
    constexpr std::size_t segmentBytes = 16384U;
    constexpr std::size_t reservedBytes = 4U * segmentBytes;
    void* const base = mpcabi::test::freeHighBase(reservedBytes);
    EXPECT_TRUE(base != nullptr);
    mpcabi::heap::ServerHeap heap{heapName("requested_base"), reservedBytes, segmentBytes, 4U,
                                  mpcabi::test::atBase(base)};
    EXPECT_TRUE(heap.heap().fixedBaseAddress() == base);
    // Segment 0 and a segment added later lie in place after the base.
    const std::uintptr_t baseAddress = mpcabi::detail::addressFromPointer(base);
    const std::uintptr_t firstPayload = mpcabi::heap::FirstBlockOffset + sizeof(mpcabi::heap::detail::BlockHeader);
    void* const first = heap.malloc(heap.heap().maxAllocationBytes());
    void* const second = heap.malloc(heap.heap().maxAllocationBytes());
    EXPECT_TRUE(mpcabi::detail::addressFromPointer(first) == (baseAddress + firstPayload));
    EXPECT_TRUE(mpcabi::detail::addressFromPointer(second) == (baseAddress + segmentBytes + firstPayload));
    heap.free(second);
    heap.free(first);

    // A misaligned base and a window that would pass the end of the address space are argument errors.
    const auto misaligned = heapErrorOf(
        [&]()
        {
            const mpcabi::heap::ServerHeap other{heapName("requested_base_misaligned"), reservedBytes, segmentBytes, 4U,
                                                 mpcabi::test::atBase(static_cast<unsigned char*>(base) + 1U)};
        });
    EXPECT_TRUE(misaligned.first == mpcabi::detail::LastErrorCode::InvalidArgument);
    void* const top = mpcabi::detail::pointerFromAddress<void>(std::numeric_limits<std::uintptr_t>::max() - 65535U);
    const auto pastTheEnd = heapErrorOf(
        [&]()
        {
            const mpcabi::heap::ServerHeap other{heapName("requested_base_top"), reservedBytes, segmentBytes, 4U,
                                                 mpcabi::test::atBase(top)};
        });
    EXPECT_TRUE(pastTheEnd.first == mpcabi::detail::LastErrorCode::InvalidArgument);
    EXPECT_TRUE(mentions(pastTheEnd.second, "end of the address space"));
}

TEST(SharedHeapOptions, OpenerChecksTheRequestedBase)
{
    const std::string name = heapName("opener_base");
    const mpcabi::heap::ServerHeap owner{name, 32768U, 8192U, 4U};
    void* const base = owner.heap().fixedBaseAddress();
    // 64 KiB further keeps the base aligned on every platform.
    void* const other = static_cast<unsigned char*>(base) + 65536U;
    const auto wrong = heapErrorOf([&]() { const mpcabi::heap::ClientHeap client{name, mpcabi::test::atBase(other)}; });
    EXPECT_TRUE(wrong.first == mpcabi::detail::LastErrorCode::ProtocolMismatch);
    EXPECT_TRUE(mentions(wrong.second, "fixed base address"));
    // The published base passes; in the owner's process the open then finds the owner's window there.
    const auto right = heapErrorOf([&]() { const mpcabi::heap::ClientHeap client{name, mpcabi::test::atBase(base)}; });
    EXPECT_TRUE(right.first == mpcabi::detail::LastErrorCode::OsError);
    EXPECT_TRUE(mentions(right.second, "shared heap window at "));
}

namespace
{
    constexpr std::size_t RecoveryReservedBytes = 65536U;
    constexpr std::size_t RecoverySegmentBytes = 16384U;
    constexpr std::size_t RecoverySegments = 4U;

    /// A heap this process owns, at a base the operating system chose.
    struct OwnedHeap final
    {
        explicit OwnedHeap(const std::string& heapName)
            : heap{mpcabi::test::ownedHeap(heapName, RecoveryReservedBytes, RecoverySegmentBytes, RecoverySegments)}
        {
        }

        mpcabi::heap::SharedHeap heap;
    };
} // namespace

TEST(SharedHeapRecovery, RecoversWhenTheLockOwnerThreadDiesWithConsistentMetadata)
{
    OwnedHeap owned{heapName("recover_thread")};
    void* const before = owned.heap.malloc(64U);
    EXPECT_TRUE(before != nullptr);
    std::thread owner{[&owned]()
                      { EXPECT_TRUE(mpcabi::heap::detail::HeapTestAccess::lockAndAbandon(owned.heap, false)); }};
    owner.join();

    mpcabi::detail::clearLastError();
    void* const after = owned.heap.malloc(64U);
    EXPECT_TRUE(after != nullptr);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::None);
    owned.heap.free(before);
    owned.heap.free(after);
    EXPECT_TRUE(owned.heap.checkInvariants());
    void* const again = owned.heap.calloc(4U, 16U);
    EXPECT_TRUE(again != nullptr);
    owned.heap.free(again);
}

TEST(SharedHeapRecovery, RetiresTheHeapWhenTheDeadOwnerLeftItInconsistent)
{
    OwnedHeap owned{heapName("retire_thread")};
    void* const before = owned.heap.malloc(64U);
    EXPECT_TRUE(before != nullptr);
    std::thread owner{[&owned]()
                      { EXPECT_TRUE(mpcabi::heap::detail::HeapTestAccess::lockAndAbandon(owned.heap, true)); }};
    owner.join();

    mpcabi::detail::clearLastError();
    EXPECT_TRUE(owned.heap.malloc(64U) == nullptr);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::Abandoned);
    mpcabi::detail::clearLastError();
    owned.heap.free(before);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::Abandoned);
    mpcabi::detail::clearLastError();
    EXPECT_TRUE(owned.heap.calloc(2U, 8U) == nullptr);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::Abandoned);
}

TEST(SharedHeapRecovery, HandlesAProcessKilledInsideAHeapCriticalSection)
{
    for (const bool corrupt : {false, true})
    {
        const std::string name = heapName(corrupt ? "killed_corrupt" : "killed_clean");
        CHeapHandle heap{};
        EXPECT_EQ(mpcabi_heap_create(name.c_str(), RecoveryReservedBytes, RecoverySegmentBytes, RecoverySegments,
                                     nullptr, &heap.handle),
                  mpcabi_status_ok);
        void* const before = mpcabi_heap_malloc(heap.handle, 64U);
        EXPECT_TRUE(before != nullptr);

        mpcabi::test::SyncChildBlock block{name + ".ready"};
        mpcabi::test::ChildProcess child{MPCABI_TEST_SYNC_CHILD,
                                         {"hold-heap", block.name, name, corrupt ? "corrupt" : "clean"}};
        const mpcabi::test::ChangeWait ready = mpcabi::test::waitForChange(block.ready, 0U, std::chrono::seconds{20});
        EXPECT_EQ(ready.value, 1U);
        EXPECT_FALSE(ready.timedOut);
        EXPECT_FALSE(ready.failed);
        child.kill();
        EXPECT_TRUE(child.waitForExit(std::chrono::seconds{20}).exited);

        // Successful calls leave the last error as it was: clear it before the calls whose outcome it shows.
        mpcabi_last_error_clear();
        void* const after = mpcabi_heap_malloc(heap.handle, 64U);
        if (corrupt)
        {
            EXPECT_TRUE(after == nullptr);
            EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_abandoned);
            EXPECT_TRUE(std::strlen(mpcabi_last_error_message()) > 0U);
            EXPECT_EQ(mpcabi_heap_free(heap.handle, before), mpcabi_status_abandoned);
            void* pointer = notNull();
            EXPECT_EQ(mpcabi_heap_alloc(heap.handle, 64U, &pointer), mpcabi_status_abandoned);
            EXPECT_TRUE(pointer == nullptr);
        }
        else
        {
            EXPECT_TRUE(after != nullptr);
            EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_ok);
            EXPECT_EQ(mpcabi_heap_free(heap.handle, after), mpcabi_status_ok);
            EXPECT_EQ(mpcabi_heap_free(heap.handle, before), mpcabi_status_ok);
            EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_ok);
        }
    }
}

namespace
{
    /// More than half the payload of a recovery heap segment, so each allocation of this size starts a new segment.
    constexpr std::size_t RecoverySegmentFillBytes = 10000U;
} // namespace

TEST(SharedHeapRecovery, RecoversWhenSegmentsAreNotMappedByTheRecoveringHandle)
{
    OwnedHeap owned{heapName("recover_unmapped")};
    std::vector<void*> blocks{};
    blocks.reserve(3U);
    for (std::size_t index = 0U; index < 3U; ++index)
    {
        blocks.push_back(owned.heap.malloc(RecoverySegmentFillBytes));
    }
    EXPECT_EQ(owned.heap.segmentCount(), 3U);
    // Like a handle that opened the heap before the owner added segments 1 and 2.
    EXPECT_TRUE(mpcabi::heap::detail::HeapTestAccess::forgetSegmentMapping(owned.heap, 1U));
    EXPECT_TRUE(mpcabi::heap::detail::HeapTestAccess::forgetSegmentMapping(owned.heap, 2U));
    std::thread owner{[&owned]()
                      { EXPECT_TRUE(mpcabi::heap::detail::HeapTestAccess::lockAndAbandon(owned.heap, false)); }};
    owner.join();

    // Recovery maps segments 1 and 2 to check them, and keeps the heap.
    mpcabi::detail::clearLastError();
    void* const after = owned.heap.malloc(64U);
    EXPECT_TRUE(after != nullptr);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::None);
    EXPECT_TRUE(mpcabi::heap::detail::probeFaultAddress(blocks[1]) ==
                mpcabi::heap::detail::FaultAddressResolution::AlreadyMapped);
    EXPECT_TRUE(mpcabi::heap::detail::probeFaultAddress(blocks[2]) ==
                mpcabi::heap::detail::FaultAddressResolution::AlreadyMapped);
    EXPECT_TRUE(owned.heap.checkInvariants());
    owned.heap.free(after);
    for (void* const block : blocks)
    {
        owned.heap.free(block);
    }
    EXPECT_TRUE(owned.heap.checkInvariants());
}

TEST(SharedHeapRecovery, RecoversAfterALazyMapping)
{
    OwnedHeap owned{heapName("recover_lazy")};
    void* const first = owned.heap.malloc(RecoverySegmentFillBytes);
    auto* const second = static_cast<int*>(owned.heap.malloc(RecoverySegmentFillBytes));
    EXPECT_EQ(owned.heap.segmentCount(), 2U);
    *second = 77;
    EXPECT_TRUE(mpcabi::heap::detail::HeapTestAccess::forgetSegmentMapping(owned.heap, 1U));
    // The fault backend maps segment 1 for this read; recovery must use that mapping, not map the segment again.
    EXPECT_EQ(*static_cast<const volatile int*>(second), 77);
    std::thread owner{[&owned]()
                      { EXPECT_TRUE(mpcabi::heap::detail::HeapTestAccess::lockAndAbandon(owned.heap, false)); }};
    owner.join();

    mpcabi::detail::clearLastError();
    void* const after = owned.heap.malloc(64U);
    EXPECT_TRUE(after != nullptr);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::None);
    owned.heap.free(after);
    owned.heap.free(second);
    owned.heap.free(first);
    EXPECT_TRUE(owned.heap.checkInvariants());
}

TEST(SharedHeapRecovery, CouldNotVerifyRetiresWithItsOwnMessage)
{
    const std::string name = heapName("could_not_verify");
    OwnedHeap owned{name};
    void* const first = owned.heap.malloc(RecoverySegmentFillBytes);
    void* const second = owned.heap.malloc(RecoverySegmentFillBytes);
    EXPECT_TRUE((first != nullptr) && (second != nullptr));
    EXPECT_EQ(owned.heap.segmentCount(), 2U);

    // The child opens the heap, which maps both segments there, and dies holding the heap lock.
    mpcabi::test::SyncChildBlock block{name + ".ready"};
    mpcabi::test::ChildProcess child{MPCABI_TEST_SYNC_CHILD, {"hold-heap", block.name, name, "clean"}};
    const mpcabi::test::ChangeWait ready = mpcabi::test::waitForChange(block.ready, 0U, std::chrono::seconds{20});
    EXPECT_EQ(ready.value, 1U);
    EXPECT_FALSE(ready.timedOut);
    EXPECT_FALSE(ready.failed);
    // Segment 1 now lives only in the child: its name is gone (POSIX), or the child holds the last handle (Windows).
    EXPECT_TRUE(mpcabi::heap::detail::HeapTestAccess::destroySegmentForTest(owned.heap, 1U));
    child.kill();
    EXPECT_TRUE(child.waitForExit(std::chrono::seconds{20}).exited);

    mpcabi::detail::clearLastError();
    EXPECT_TRUE(owned.heap.malloc(64U) == nullptr);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::Abandoned);
    EXPECT_TRUE(std::strstr(mpcabi::detail::lastErrorMessage(), "could not verify segment 1 after a lock owner died") !=
                nullptr);
    mpcabi::detail::clearLastError();
    owned.heap.free(first);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::Abandoned);
}

// Every heap needs the fault backend, so the tests run only where it runs; elsewhere the executable exits with
// SkipExitCode, or fails under MPCABI_REQUIRE_FAULT_BACKEND=1.
int mpcabi::test::prepare(int, char**)
{
    const int gate = faultBackendGate();
    return (gate == 0) ? RunTests : gate;
}
