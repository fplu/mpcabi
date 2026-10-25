#include "support/heap_addresses.hpp"

#include <chrono>
#include <csignal>
#include <fstream>
#include <gtest/gtest.h>
#include <mpcabi/heap/detail/testing.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace
{
    /// Returns a heap name that is stable for one test process.
    std::string heapName(const char* const suffix)
    {
        static const std::string testRunId = std::to_string(
            static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
            1000000000ULL);
        return std::string{"mpcabi.test.heap.posix."} + suffix + "." + testRunId;
    }

    std::size_t hostPageBytesForTest() noexcept
    {
        const long value = ::sysconf(_SC_PAGESIZE);
        return (value <= 0L) ? 4096U : static_cast<std::size_t>(value);
    }

    /// Permissions ("rw-s", "---p", ...) of the /proc/self/maps line that holds `address`; empty when unmapped.
    std::string mappingPermissions(const void* const address)
    {
        const auto target = static_cast<unsigned long long>(mpcabi::detail::addressFromPointer(address));
        std::ifstream maps{"/proc/self/maps"};
        std::string range{};
        std::string permissions{};
        std::string rest{};
        while (maps >> range >> permissions)
        {
            std::getline(maps, rest);
            const std::size_t dash = range.find('-');
            const unsigned long long start = std::stoull(range.substr(0U, dash), nullptr, 16);
            const unsigned long long end = std::stoull(range.substr(dash + 1U), nullptr, 16);
            if ((start <= target) && (target < end))
            {
                return permissions;
            }
        }
        return std::string{};
    }
} // namespace

TEST(SharedHeap, MapsSegmentAtFixedAddress)
{
    constexpr std::size_t bytes = 8192U;
    // Far from where the fault backend's own mappings go, which a range freed a moment ago would attract.
    void* const base = mpcabi::test::freeHighBase(bytes);
    EXPECT_TRUE(base != nullptr);
    mpcabi::heap::SharedHeap heap = mpcabi::test::ownedHeap(heapName("fixed"), bytes, bytes, 1U, base);
    void* const pointer = heap.malloc(64U);
    EXPECT_TRUE(pointer >= base);
    EXPECT_TRUE(pointer < static_cast<void*>(static_cast<unsigned char*>(base) + bytes));
    heap.free(pointer);
}

TEST(SharedHeap, FixedAddressHeapReportsRawPointerCapability)
{
    constexpr std::size_t bytes = 8192U;
    void* const base = mpcabi::test::freeHighBase(bytes);
    EXPECT_TRUE(base != nullptr);
    mpcabi::heap::SharedHeap heap = mpcabi::test::ownedHeap(heapName("raw_capability"), bytes, bytes, 1U, base);
    EXPECT_TRUE(heap.valid());
    EXPECT_TRUE(heap.fixedBaseAddress() == base);
}

TEST(SharedHeapOptions, PosixModeAppliesToEveryHeapObject)
{
    constexpr std::size_t segmentBytes = 16384U;
    const std::string name = heapName("posix_mode");
    mpcabi::heap::HeapOptions options{};
    options.access.posixMode = 0640U;
    mpcabi::heap::ServerHeap heap{name, 2U * segmentBytes, segmentBytes, 2U, options};
    // Segment 1 is added later, with the mode the heap kept.
    void* const first = heap.malloc(heap.heap().maxAllocationBytes());
    void* const second = heap.malloc(heap.heap().maxAllocationBytes());
    EXPECT_EQ(heap.heap().segmentCount(), 2U);
    for (const char* const suffix : {".heap.control", ".heap.segment.0", ".heap.segment.1"})
    {
        struct stat status
        {
        };
        EXPECT_EQ(::stat(("/dev/shm/" + name + suffix).c_str(), &status), 0);
        EXPECT_EQ(static_cast<unsigned int>(status.st_mode & 07777U), 0640U);
    }
    heap.free(second);
    heap.free(first);
}

TEST(SharedHeapMapping, UnresolvedFaultPageNeverCoversASegment)
{
    // What the userfaultfd service does with a fault it could not resolve, in the three states a segment can be in.
    using mpcabi::heap::detail::blockUnresolvedFault;
    using mpcabi::heap::detail::FaultAddressResolution;
    using mpcabi::heap::detail::probeFaultAddress;
    constexpr std::size_t segmentBytes = 16384U;
    const std::size_t pageBytes = hostPageBytesForTest();
    mpcabi::heap::ServerHeap heap{heapName("unresolved_page"), 3U * segmentBytes, segmentBytes, 3U};
    // Each allocation takes a segment of its own: segments 0 and 1.
    auto* const first = static_cast<int*>(heap.malloc(10000U));
    auto* const second = static_cast<int*>(heap.malloc(10000U));
    EXPECT_TRUE((first != nullptr) && (second != nullptr));
    *first = 1;
    *second = 2;

    // A segment mapped here is left alone.
    EXPECT_TRUE(blockUnresolvedFault(first, pageBytes));
    EXPECT_TRUE(mappingPermissions(first) == "rw-s");
    EXPECT_EQ(*first, 1);

    // A committed segment not mapped here is mapped instead.
    EXPECT_TRUE(mpcabi::heap::detail::HeapTestAccess::forgetSegmentMapping(heap.heap(), 1U));
    EXPECT_TRUE(blockUnresolvedFault(second, pageBytes));
    EXPECT_TRUE(probeFaultAddress(second) == FaultAddressResolution::AlreadyMapped);
    EXPECT_TRUE(mappingPermissions(second) == "rw-s");
    EXPECT_EQ(*second, 2);

    // An uncommitted segment gets one inaccessible page, which the segment replaces once the owner creates it.
    unsigned char* const third = static_cast<unsigned char*>(heap.heap().fixedBaseAddress()) + (2U * segmentBytes);
    EXPECT_TRUE(blockUnresolvedFault(third + 64U, pageBytes));
    EXPECT_TRUE(probeFaultAddress(third) == FaultAddressResolution::NotCommitted);
    EXPECT_TRUE(mappingPermissions(third) == "---p");
#if defined(MPCABI_LINUX_FAULT_BACKEND_USERFAULTFD)
    EXPECT_TRUE(mappingPermissions(third + pageBytes) == "rw-p");
#endif
    auto* const grown = static_cast<int*>(heap.malloc(10000U));
    EXPECT_TRUE((static_cast<void*>(grown) > third) && (static_cast<void*>(grown) < third + segmentBytes));
    EXPECT_TRUE(mappingPermissions(third) == "rw-s");
    *grown = 3;
    EXPECT_EQ(*grown, 3);
    heap.free(grown);
    heap.free(second);
    heap.free(first);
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

#if defined(MPCABI_LINUX_FAULT_BACKEND_SIGNAL)
namespace
{
    /// The action that newerHandler replaced and passes every signal to: the heap's SIGSEGV hook.
    struct sigaction gHookAction
    {
    };

    /// A SIGSEGV handler installed after the heap's hook, as a crash reporter would be, that chains to the hook.
    void newerHandler(const int signalNumber, siginfo_t* const info, void* const context)
    {
        if (((gHookAction.sa_flags & SA_SIGINFO) != 0) && (gHookAction.sa_sigaction != nullptr))
        {
            gHookAction.sa_sigaction(signalNumber, info, context);
        }
    }

    struct sigaction currentAction(const int signalNumber)
    {
        struct sigaction current
        {
        };
        EXPECT_EQ(::sigaction(signalNumber, nullptr, &current), 0);
        return current;
    }

    bool isNewerHandler(const struct sigaction& action) noexcept
    {
        return ((action.sa_flags & SA_SIGINFO) != 0) && (action.sa_sigaction == &newerHandler);
    }

    /// Ends the chain a failed ReleaseKeepsANewerHandler may leave: puts the hook back as the SIGSEGV action and lets a
    /// last reference restore the action the hook replaced.
    struct NewerHandlerCleanup final
    {
        NewerHandlerCleanup() = default;
        NewerHandlerCleanup(const NewerHandlerCleanup&) = delete;
        NewerHandlerCleanup& operator=(const NewerHandlerCleanup&) = delete;

        ~NewerHandlerCleanup()
        {
            struct sigaction current
            {
            };
            if ((::sigaction(SIGSEGV, nullptr, &current) == 0) && isNewerHandler(current))
            {
                static_cast<void>(::sigaction(SIGSEGV, &gHookAction, nullptr));
                const mpcabi::heap::FaultMappingGuard last{};
            }
        }
    };
} // namespace

TEST(SharedHeapFaultMapping, ReleaseKeepsANewerHandler)
{
    const struct sigaction original = currentAction(SIGSEGV);
    const NewerHandlerCleanup cleanup{};
    {
        const mpcabi::heap::FaultMappingGuard first{};
        EXPECT_TRUE(first.installed());
        struct sigaction newer
        {
        };
        newer.sa_sigaction = &newerHandler;
        newer.sa_flags = SA_SIGINFO;
        static_cast<void>(::sigemptyset(&newer.sa_mask));
        EXPECT_EQ(::sigaction(SIGSEGV, &newer, &gHookAction), 0);
        EXPECT_TRUE((gHookAction.sa_flags & SA_ONSTACK) != 0);
    }
    // The last reference found the newer handler installed, so it left the hook in the chain.
    EXPECT_TRUE(isNewerHandler(currentAction(SIGSEGV)));
    {
        // A new first reference does not install the hook again, which would then chain to itself.
        const mpcabi::heap::FaultMappingGuard second{};
        EXPECT_TRUE(isNewerHandler(currentAction(SIGSEGV)));

        // Heap faults still reach the hook, through the newer handler.
        mpcabi::heap::ServerHeap heap{heapName("newer_handler"), 32768U, 16384U, 2U};
        void* const inSegment0 = heap.malloc(10000U);
        auto* const inSegment1 = static_cast<int*>(heap.malloc(10000U));
        EXPECT_EQ(heap.heap().segmentCount(), 2U);
        *inSegment1 = 99;
        EXPECT_TRUE(mpcabi::heap::detail::HeapTestAccess::forgetSegmentMapping(heap.heap(), 1U));
        EXPECT_EQ(*static_cast<const volatile int*>(inSegment1), 99);
        heap.free(inSegment1);
        heap.free(inSegment0);
    }
    EXPECT_TRUE(isNewerHandler(currentAction(SIGSEGV)));

    // The newer handler goes and puts the hook back; the next last reference then restores the original action.
    EXPECT_EQ(::sigaction(SIGSEGV, &gHookAction, nullptr), 0);
    {
        const mpcabi::heap::FaultMappingGuard third{};
    }
    const struct sigaction restored = currentAction(SIGSEGV);
    EXPECT_TRUE((restored.sa_flags & SA_SIGINFO) == (original.sa_flags & SA_SIGINFO));
    EXPECT_TRUE(restored.sa_handler == original.sa_handler);
}

TEST(SharedHeapFaultMapping, HookUsesTheAlternateStack)
{
    const mpcabi::heap::FaultMappingGuard guard{};
    const struct sigaction hook = currentAction(SIGSEGV);
    // A stack overflow can only be reported on the alternate stack, for the hook and the handlers it chains to.
    EXPECT_TRUE((hook.sa_flags & SA_ONSTACK) != 0);
    EXPECT_TRUE((hook.sa_flags & SA_SIGINFO) != 0);
    // Every asynchronous signal waits while the hook runs; the synchronous ones stay deliverable.
    for (const int signalNumber : {SIGINT, SIGTERM, SIGHUP, SIGUSR1, SIGUSR2, SIGALRM, SIGCHLD, SIGPIPE})
    {
        EXPECT_EQ(::sigismember(&hook.sa_mask, signalNumber), 1);
    }
    for (const int signalNumber : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGSYS})
    {
        EXPECT_EQ(::sigismember(&hook.sa_mask, signalNumber), 0);
    }
    // Lazy mapping never needs SIGBUS, so it is not hooked.
    const struct sigaction bus = currentAction(SIGBUS);
    EXPECT_FALSE(((bus.sa_flags & SA_SIGINFO) != 0) && (bus.sa_sigaction == hook.sa_sigaction));
}

TEST(SharedHeapFaultMapping, SigsegvIgnoredWithSigInfoStaysIgnored)
{
    // With SA_SIGINFO, SIG_IGN is what sa_sigaction holds; the hook must not call it as a function.
    struct sigaction ignore
    {
    };
    ignore.sa_handler = SIG_IGN;
    ignore.sa_flags = SA_SIGINFO;
    static_cast<void>(::sigemptyset(&ignore.sa_mask));
    struct sigaction original
    {
    };
    const bool ignoring = ::sigaction(SIGSEGV, &ignore, &original) == 0;
    bool hooked = false;
    {
        const mpcabi::heap::FaultMappingGuard guard{};
        struct sigaction current
        {
        };
        hooked = guard.installed() && (::sigaction(SIGSEGV, nullptr, &current) == 0) &&
                 ((current.sa_flags & SA_ONSTACK) != 0);
        // Sent, not a fault: the replaced action ignores it, and this process goes on.
        static_cast<void>(::raise(SIGSEGV));
    }
    static_cast<void>(::sigaction(SIGSEGV, &original, nullptr));
    EXPECT_TRUE(ignoring && hooked);
}
#endif
