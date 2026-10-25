// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Child process of mpcabi_heap_multiprocess_tests. Usage: mpcabi_heap_peer <mode> <block name> <heap name>
// The parent created the block (support/heap_peer_protocol.hpp) and, for every mode but seccomp, mlockall and the
// create-paused modes, which create it, the heap. Exit codes: 0 success, 1 failure (the reason goes to stderr), 2 usage
// error; the crash modes finish stage 1 and then end with SIGSEGV or an access violation, and chain-previous with
// ChainedExitCode from its own SIGSEGV handler.

#include "support/heap_peer_protocol.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mpcabi/c_api.h>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/heap/detail/fault_registry.hpp>
#include <mpcabi/heap/detail/testing.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/os/detail/publication.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <csignal>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#if defined(MPCABI_LINUX_FAULT_BACKEND_USERFAULTFD)
#include <cerrno>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#endif

namespace
{
    using mpcabi::heap::detail::FaultAddressResolution;
    using mpcabi::heap::detail::HeapTestAccess;
    using mpcabi::heap::detail::probeFaultAddress;
    using mpcabi::test::HeapPeerLink;

    /// An address no heap window holds: inside the first page, which is never mapped.
    volatile std::uintptr_t gOutsideAddress = 0x10U;

    /// Longest wait for the parent's next stage.
    constexpr std::chrono::milliseconds StepTimeout{20000};

    void require(const bool condition, const std::string& what)
    {
        if (!condition)
        {
            throw std::runtime_error{what};
        }
    }

    void requireEqual(const int actual, const int expected, const std::string& what)
    {
        if (actual != expected)
        {
            throw std::runtime_error{what + ": expected=" + std::to_string(expected) +
                                     " actual=" + std::to_string(actual)};
        }
    }

    /// The heap block the parent published in `slot`.
    int* slotPointer(const HeapPeerLink& link, const std::size_t slot) noexcept
    {
        return mpcabi::detail::pointerFromAddress<int>(static_cast<std::uintptr_t>(link.block->addresses[slot]));
    }

    /// Reads through a volatile pointer, so the access, and its fault, happens here.
    int readInt(const int* const pointer) noexcept
    {
        return *static_cast<const volatile int*>(pointer);
    }

    void writeInt(int* const pointer, const int value) noexcept
    {
        *static_cast<volatile int*>(pointer) = value;
    }

    /// Tells the parent that this process finished `stage`.
    void finishStage(HeapPeerLink& link, const std::uint32_t stage)
    {
        require(mpcabi::test::publishStage(link.childStage, stage), "waking the parent failed");
    }

    /// Waits until the parent finished `stage`.
    void awaitParentStage(HeapPeerLink& link, const std::uint32_t stage)
    {
        require(mpcabi::test::waitForStage(link.parentStage, stage, StepTimeout),
                "the parent did not finish stage " + std::to_string(stage));
    }

    /// Reads the parent's value in `slot`, which must lie in a segment this process has not mapped, through the
    /// fault backend.
    int readThroughFaultBackend(const HeapPeerLink& link, const std::size_t slot)
    {
        const int* const value = slotPointer(link, slot);
        require(probeFaultAddress(value) == FaultAddressResolution::NotMapped,
                "slot " + std::to_string(slot) + " lies in a segment mapped before the first touch");
        const int read = readInt(value);
        require(probeFaultAddress(value) == FaultAddressResolution::AlreadyMapped,
                "the fault backend did not record the mapping of slot " + std::to_string(slot));
        return read;
    }

    /// Closes a C heap handle when the mode returns or throws.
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

    /// Called by the crash modes right before the access they die of: turns off the Windows error dialog, and the
    /// Linux core dump that a core_pattern helper may collect, then finishes stage 1, so the parent can tell that
    /// access from a crash before it.
    void prepareToCrash(HeapPeerLink& link)
    {
#if defined(_WIN32)
        static_cast<void>(::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX));
#else
        static_cast<void>(::prctl(PR_SET_DUMPABLE, 0UL, 0UL, 0UL, 0UL));
#endif
        finishStage(link, 1U);
    }

    /// fault-client: unmaps segment 0 here again, then reads the parent's value through the fault backend.
    int runFaultClient(HeapPeerLink& link, const char* const heapName)
    {
        mpcabi::heap::ClientHeap heap{heapName};
        // Opening mapped segment 0, which holds the value; unmapping it here sends the read through the fault path.
        require(HeapTestAccess::forgetSegmentMapping(heap.heap(), 0U), "segment 0 was not mapped after open");
        const int* const value = slotPointer(link, 0U);
        require(probeFaultAddress(value) == FaultAddressResolution::NotMapped, "segment 0 is still mapped");
        requireEqual(readInt(value), link.block->values[0], "value read through the fault backend");
        require(probeFaultAddress(value) == FaultAddressResolution::AlreadyMapped,
                "the fault backend did not record the mapping");
        return EXIT_SUCCESS;
    }

    /// follow-growth: opens the heap while it has one segment, then reads the values the owner put in segments 3, 1
    /// and 2 after the open, in that order, through the fault backend, and writes each back plus
    /// HeapPeerWriteBackOffset.
    int runFollowGrowth(HeapPeerLink& link, const char* const heapName)
    {
        mpcabi::heap::ClientHeap heap{heapName};
        require(heap.heap().segmentCount() == 1U, "the heap had more than one segment at open");
        finishStage(link, 1U);
        awaitParentStage(link, 1U);
        for (const std::size_t slot : {3U, 1U, 2U})
        {
            requireEqual(readThroughFaultBackend(link, slot), link.block->values[slot],
                         "value in segment " + std::to_string(slot));
            writeInt(slotPointer(link, slot), link.block->values[slot] + mpcabi::test::HeapPeerWriteBackOffset);
        }
        finishStage(link, 2U);
        return EXIT_SUCCESS;
    }

    /// concurrent-touch: four threads read one value in a segment created after the open at the same time, so
    /// several of them fault on the segment before it is mapped. Each must see the value.
    int runConcurrentTouch(HeapPeerLink& link, const char* const heapName)
    {
        mpcabi::heap::ClientHeap heap{heapName};
        finishStage(link, 1U);
        awaitParentStage(link, 1U);
        const int* const value = slotPointer(link, 0U);
        require(probeFaultAddress(value) == FaultAddressResolution::NotMapped,
                "the segment is mapped before the touch");
        constexpr std::size_t threadCount = 4U;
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
                    seen[index] = readInt(value);
                });
        }
        const auto deadline = std::chrono::steady_clock::now() + StepTimeout;
        while ((waiting.load(std::memory_order_acquire) < threadCount) && (std::chrono::steady_clock::now() < deadline))
        {
            std::this_thread::yield();
        }
        start.store(true, std::memory_order_release);
        for (std::thread& thread : threads)
        {
            thread.join();
        }
        for (std::size_t index = 0U; index < threadCount; ++index)
        {
            requireEqual(seen[index], link.block->values[0], "value seen by thread " + std::to_string(index));
        }
        require(probeFaultAddress(value) == FaultAddressResolution::AlreadyMapped, "the segment is not mapped");
        // A second mapper would have failed on Windows (no placeholder left) or left two owners of the range.
        require(heap.heap().refresh(), std::string{"refresh failed: "} + mpcabi::detail::lastErrorMessage());
        return EXIT_SUCCESS;
    }

    /// free-new-segment: frees the parent's block in a segment created after the open, which this process never
    /// touched.
    int runFreeNewSegment(HeapPeerLink& link, const char* const heapName)
    {
        mpcabi::heap::ClientHeap heap{heapName};
        finishStage(link, 1U);
        awaitParentStage(link, 1U);
        int* const block = slotPointer(link, 0U);
        require(probeFaultAddress(block) == FaultAddressResolution::NotMapped, "the segment is mapped before the free");
        mpcabi::detail::clearLastError();
        heap.free(block);
        require(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::None,
                std::string{"free failed: "} + mpcabi::detail::lastErrorMessage());
        require(probeFaultAddress(block) == FaultAddressResolution::AlreadyMapped, "free did not map the segment");
        return EXIT_SUCCESS;
    }

    /// c-follow-growth: opens the heap through the C API while it has one segment, reads the values the owner put in
    /// later segments through the fault backend, writes the first back plus HeapPeerWriteBackOffset and frees the
    /// second block through its handle.
    int runCFollowGrowth(HeapPeerLink& link, const char* const heapName)
    {
        CHeapHandle heap{};
        require(mpcabi_heap_open(heapName, nullptr, &heap.handle) == mpcabi_status_ok,
                std::string{"opening the heap failed: "} + mpcabi_last_error_message());
        finishStage(link, 1U);
        awaitParentStage(link, 1U);
        int* const second = slotPointer(link, 0U);
        int* const third = slotPointer(link, 1U);
        // contains answers for committed segments that this process has not mapped yet.
        int containsSecond = 0;
        int containsThird = 0;
        require((mpcabi_heap_contains(heap.handle, second, &containsSecond) == mpcabi_status_ok) &&
                    (mpcabi_heap_contains(heap.handle, third, &containsThird) == mpcabi_status_ok) &&
                    (containsSecond == 1) && (containsThird == 1),
                "the handle does not contain the owner's new blocks");
        requireEqual(readThroughFaultBackend(link, 0U), link.block->values[0], "value in segment 1");
        requireEqual(readThroughFaultBackend(link, 1U), link.block->values[1], "value in segment 2");
        writeInt(second, link.block->values[0] + mpcabi::test::HeapPeerWriteBackOffset);
        require(mpcabi_heap_free(heap.handle, third) == mpcabi_status_ok,
                std::string{"free failed: "} + mpcabi_last_error_message());
        finishStage(link, 2U);
        return EXIT_SUCCESS;
    }

    /// lazy-recovery: maps the segment the owner added after the open through the fault backend; once another
    /// process died holding the heap lock, allocates. The allocation finds the lock owner dead, checks every segment
    /// through the mappings this process has, and keeps the heap.
    int runLazyRecovery(HeapPeerLink& link, const char* const heapName)
    {
        mpcabi::heap::ClientHeap heap{heapName};
        finishStage(link, 1U);
        awaitParentStage(link, 1U);
        requireEqual(readThroughFaultBackend(link, 0U), link.block->values[0], "value in segment 1");
        finishStage(link, 2U);
        awaitParentStage(link, 2U);
        mpcabi::detail::clearLastError();
        void* const block = heap.malloc(64U);
        require(block != nullptr, std::string{"the heap was retired: "} + mpcabi::detail::lastErrorMessage());
        require(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::None,
                std::string{"recovery reported: "} + mpcabi::detail::lastErrorMessage());
        heap.free(block);
        requireEqual(readInt(slotPointer(link, 0U)), link.block->values[0], "value in segment 1 after the recovery");
        finishStage(link, 3U);
        return EXIT_SUCCESS;
    }

    /// cannot-grow: opens the heap, whose segments all hold a block, and requires that the largest allocation fails
    /// with Exhausted, saying that only the owner adds segments, and adds none.
    int runCannotGrow(const char* const heapName)
    {
        mpcabi::heap::ClientHeap heap{heapName};
        const std::size_t segments = heap.heap().segmentCount();
        mpcabi::detail::clearLastError();
        require(heap.malloc(heap.heap().maxAllocationBytes()) == nullptr, "an opener's largest allocation succeeded");
        require(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::Exhausted,
                std::string{"the allocation failed with another error: "} + mpcabi::detail::lastErrorMessage());
        require(std::strstr(mpcabi::detail::lastErrorMessage(), "only the owner adds segments") != nullptr,
                std::string{"the message does not say why: "} + mpcabi::detail::lastErrorMessage());
        require(heap.heap().segmentCount() == segments, "the opener added a segment");
        return EXIT_SUCCESS;
    }

    /// Adds HeapPeerWriteBackOffset to the value in every slot the parent published, then allocates, writes and frees
    /// a block.
    int useHeap(HeapPeerLink& link, mpcabi::heap::ClientHeap& heap)
    {
        for (std::size_t slot = 0U; (slot < mpcabi::test::HeapPeerSlotCount) && (link.block->addresses[slot] != 0U);
             ++slot)
        {
            int* const value = slotPointer(link, slot);
            requireEqual(readInt(value), link.block->values[slot], "value in slot " + std::to_string(slot));
            writeInt(value, link.block->values[slot] + mpcabi::test::HeapPeerWriteBackOffset);
        }
        mpcabi::detail::clearLastError();
        auto* const block = static_cast<int*>(heap.malloc(sizeof(int)));
        require(block != nullptr, std::string{"allocating failed: "} + mpcabi::detail::lastErrorMessage());
        writeInt(block, 1);
        heap.free(block);
        require(mpcabi::detail::lastErrorCode() == mpcabi::detail::LastErrorCode::None,
                std::string{"freeing failed: "} + mpcabi::detail::lastErrorMessage());
        return EXIT_SUCCESS;
    }

    /// use-heap: opens the heap and uses it (useHeap).
    int runUseHeap(HeapPeerLink& link, const char* const heapName)
    {
        mpcabi::heap::ClientHeap heap{heapName};
        return useHeap(link, heap);
    }

    /// The creation pause of create-paused: tells the parent that segment 0 exists and the heap is not published
    /// (stage 1), then waits for the parent's go (stage 1).
    void pauseCreation(void* const context)
    {
        HeapPeerLink& link = *static_cast<HeapPeerLink*>(context);
        finishStage(link, 1U);
        awaitParentStage(link, 1U);
    }

    /// create-paused: creates the heap at the base the parent put in slot 0 and pauses before publishing it, until
    /// the parent says go or kills this process; then tells the parent the heap exists (stage 2) and keeps it until
    /// the parent is done with it (stage 2).
    int runCreatePaused(HeapPeerLink& link, const char* const heapName)
    {
        HeapTestAccess::setCreationPauseForTest(&pauseCreation, &link);
        mpcabi::heap::HeapOptions options{};
        options.fixedBaseAddress = slotPointer(link, 0U);
        const mpcabi::heap::ServerHeap heap{heapName, 65536U, 16384U, 4U, options};
        finishStage(link, 2U);
        awaitParentStage(link, 2U);
        return EXIT_SUCCESS;
    }

#if defined(_WIN32)
    /// use-global-heap: requires that no heap of the name is in the Local namespace, then opens it in the Global one
    /// and uses it (useHeap).
    int runUseGlobalHeap(HeapPeerLink& link, const char* const heapName)
    {
        bool notLocal = false;
        try
        {
            const mpcabi::heap::ClientHeap local{heapName};
        }
        catch (const mpcabi::heap::HeapError& error)
        {
            notLocal = error.code() == mpcabi::detail::LastErrorCode::OsError;
        }
        require(notLocal, "the heap opened in the Local namespace");
        mpcabi::heap::HeapOptions options{};
        options.access.objectNamespace = mpcabi::os::ObjectNamespace::Global;
        mpcabi::heap::ClientHeap heap{heapName, options};
        return useHeap(link, heap);
    }
#endif

    /// touch-uncommitted (crash): reads an address inside the heap window, in a segment the owner never created.
    int runTouchUncommitted(HeapPeerLink& link, const char* const heapName)
    {
        const mpcabi::heap::ClientHeap heap{heapName};
        const int* const address = slotPointer(link, 0U);
        require(probeFaultAddress(address) == FaultAddressResolution::NotCommitted,
                "the address does not lie in an uncommitted segment of the heap");
        prepareToCrash(link);
        const int value = readInt(address);
        std::fprintf(stderr, "read %d from an uncommitted segment without a fault\n", value);
        return EXIT_FAILURE;
    }

#if defined(MPCABI_LINUX_FAULT_BACKEND_SIGNAL)
    /// send-sigsegv (crash, signal backend): sends itself a SIGSEGV with sigqueue whose siginfo names a committed
    /// segment that this process has not mapped. The hook must not take the signal for a fault there and map the
    /// segment: the default action ends the process.
    int runSendSigsegv(HeapPeerLink& link, const char* const heapName)
    {
        mpcabi::heap::ClientHeap heap{heapName};
        require(HeapTestAccess::forgetSegmentMapping(heap.heap(), 0U), "segment 0 was not mapped after open");
        int* const target = slotPointer(link, 0U);
        require(probeFaultAddress(target) == FaultAddressResolution::NotMapped, "segment 0 is still mapped");
        prepareToCrash(link);
        siginfo_t info{};
        info.si_signo = SIGSEGV;
        info.si_code = SI_QUEUE;
        // kill, tgkill and sigqueue put the sender's pid and uid in these bytes; here they name heap memory.
        info.si_addr = target;
        require(::syscall(SYS_rt_tgsigqueueinfo, static_cast<long>(::getpid()), ::syscall(SYS_gettid),
                          static_cast<long>(SIGSEGV), &info) == 0L,
                "rt_tgsigqueueinfo failed");
        std::fprintf(stderr, "a SIGSEGV sent with sigqueue did not end the process; segment 0 is %s\n",
                     (probeFaultAddress(target) == FaultAddressResolution::AlreadyMapped) ? "mapped" : "not mapped");
        return EXIT_FAILURE;
    }

    /// Exit code of chain-previous when its own handler saw what it expected.
    constexpr int ChainedExitCode = 42;

    /// Exit code of chain-previous when its own handler saw another signal, address or mask.
    constexpr int ChainMismatchExitCode = 43;

    /// Address of the inaccessible page chain-previous reads outside every heap window.
    std::atomic<std::uintptr_t> gChainFaultAddress{0U};

    /// The SIGSEGV handler chain-previous installs before the heap's hook replaces it. The hook must pass it the
    /// fault outside every heap, with this handler's mask added and SIGSEGV still blocked, and no heap fault. Its mask
    /// holds SIGBUS, which the hook's own mask leaves out, so only the handler's mask can block it.
    void previousHandler(const int signalNumber, siginfo_t* const info, void* const context)
    {
        static_cast<void>(context);
        sigset_t current;
        const bool masked = (::pthread_sigmask(SIG_SETMASK, nullptr, &current) == 0) &&
                            (::sigismember(&current, SIGBUS) == 1) && (::sigismember(&current, SIGSEGV) == 1);
        const bool expected =
            (signalNumber == SIGSEGV) && (info != nullptr) && (info->si_code > 0) &&
            (mpcabi::detail::addressFromPointer(info->si_addr) == gChainFaultAddress.load(std::memory_order_acquire));
        ::_exit((masked && expected) ? ChainedExitCode : ChainMismatchExitCode);
    }

    /// chain-previous (signal backend): installs a SIGSEGV handler, then opens the heap, whose hook replaces it. The
    /// hook resolves a heap fault itself and passes a fault outside every heap to the handler, which ends the process
    /// with ChainedExitCode.
    int runChainPrevious(const HeapPeerLink& link, const char* const heapName)
    {
        struct sigaction previous
        {
        };
        previous.sa_sigaction = &previousHandler;
        previous.sa_flags = SA_SIGINFO;
        static_cast<void>(::sigemptyset(&previous.sa_mask));
        static_cast<void>(::sigaddset(&previous.sa_mask, SIGBUS));
        require(::sigaction(SIGSEGV, &previous, nullptr) == 0, "installing the previous handler failed");
        mpcabi::heap::ClientHeap heap{heapName};
        require(HeapTestAccess::forgetSegmentMapping(heap.heap(), 0U), "segment 0 was not mapped after open");
        requireEqual(readThroughFaultBackend(link, 0U), link.block->values[0], "value read through the hook");
        const long pageBytes = ::sysconf(_SC_PAGESIZE);
        void* const page =
            ::mmap(nullptr, static_cast<std::size_t>(pageBytes), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        require(page != MAP_FAILED, "mapping an inaccessible page failed");
        gChainFaultAddress.store(mpcabi::detail::addressFromPointer(page), std::memory_order_release);
        const int value = readInt(static_cast<const int*>(page));
        std::fprintf(stderr, "read %d from an inaccessible page without a fault\n", value);
        return EXIT_FAILURE;
    }
#endif

#if defined(MPCABI_LINUX_FAULT_BACKEND_USERFAULTFD)
#if defined(__x86_64__)
    constexpr std::uint32_t BuildAuditArchitecture = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
    constexpr std::uint32_t BuildAuditArchitecture = AUDIT_ARCH_AARCH64;
#elif defined(__i386__)
    constexpr std::uint32_t BuildAuditArchitecture = AUDIT_ARCH_I386;
#else
    /// Unknown here: the seccomp mode then fails instead of filtering the wrong system call numbers.
    constexpr std::uint32_t BuildAuditArchitecture = 0U;
#endif

    sock_filter filterStatement(const unsigned int code, const std::uint32_t argument) noexcept
    {
        return sock_filter{static_cast<std::uint16_t>(code), 0U, 0U, argument};
    }

    sock_filter filterJump(const unsigned int code, const std::uint32_t argument, const std::uint8_t whenTrue,
                           const std::uint8_t whenFalse) noexcept
    {
        return sock_filter{static_cast<std::uint16_t>(code), whenTrue, whenFalse, argument};
    }

    /// Makes userfaultfd(2) fail with EPERM in this process, as a container's seccomp policy can. Every other system
    /// call, and every call made with another architecture's numbers, passes.
    void refuseUserfaultfd()
    {
        require(BuildAuditArchitecture != 0U, "no audit architecture is known for this build");
        std::array<sock_filter, 6U> program{
            {filterStatement(BPF_LD | BPF_W | BPF_ABS, static_cast<std::uint32_t>(offsetof(struct seccomp_data, arch))),
             filterJump(BPF_JMP | BPF_JEQ | BPF_K, BuildAuditArchitecture, 0U, 3U),
             filterStatement(BPF_LD | BPF_W | BPF_ABS, static_cast<std::uint32_t>(offsetof(struct seccomp_data, nr))),
             filterJump(BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(__NR_userfaultfd), 0U, 1U),
             filterStatement(BPF_RET | BPF_K,
                             SECCOMP_RET_ERRNO | (static_cast<std::uint32_t>(EPERM) & SECCOMP_RET_DATA)),
             filterStatement(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)}};
        sock_fprog filter{};
        filter.len = static_cast<unsigned short>(program.size());
        filter.filter = program.data();
        require(::prctl(PR_SET_NO_NEW_PRIVS, 1UL, 0UL, 0UL, 0UL) == 0, "PR_SET_NO_NEW_PRIVS failed");
        require(::prctl(PR_SET_SECCOMP, static_cast<unsigned long>(SECCOMP_MODE_FILTER), &filter) == 0,
                "installing the seccomp filter failed");
    }

    /// Requires that heap creation under `heapName` fails, in C++ and through the C API, with OsError naming
    /// `cause`, and that the backend reports itself unavailable.
    void requireCreationRefused(const char* const heapName, const char* const cause)
    {
        require(!mpcabi::heap::faultMappingBackendAvailable(), "the fault backend reports itself available");
        std::string message{};
        try
        {
            const mpcabi::heap::ServerHeap heap{heapName, 65536U, 16384U, 4U};
        }
        catch (const mpcabi::heap::HeapError& error)
        {
            require(error.code() == mpcabi::detail::LastErrorCode::OsError,
                    std::string{"ServerHeap failed with another code: "} + error.what());
            message = error.what();
        }
        require(message.find(cause) != std::string::npos,
                "ServerHeap did not fail naming " + std::string{cause} + ": '" + message + "'");
        CHeapHandle heap{};
        require(mpcabi_heap_create(heapName, 65536U, 16384U, 4U, nullptr, &heap.handle) == mpcabi_status_os_error,
                "mpcabi_heap_create did not return os_error");
        require(heap.handle == nullptr, "mpcabi_heap_create returned a handle");
        require((mpcabi_last_error_code() == mpcabi_status_os_error) &&
                    (std::strstr(mpcabi_last_error_message(), cause) != nullptr),
                std::string{"the C last error does not name the cause: '"} + mpcabi_last_error_message() + "'");
    }

    /// seccomp (userfaultfd backend): with userfaultfd(2) refused, heaps cannot be created and say why.
    int runSeccomp(const char* const heapName)
    {
        refuseUserfaultfd();
        requireCreationRefused(heapName, "userfaultfd");
        return EXIT_SUCCESS;
    }

    /// mlockall (userfaultfd backend): once every new mapping is locked, a heap window would be populated as it is
    /// reserved and never fault, so heaps cannot be created and say why.
    int runMlockall(const char* const heapName)
    {
        require(::mlockall(MCL_FUTURE) == 0, "mlockall(MCL_FUTURE) failed");
        requireCreationRefused(heapName, "mlockall(MCL_FUTURE)");
        return EXIT_SUCCESS;
    }
#endif

    /// touch-outside (crash): with the heap open, reads an address that no heap window holds.
    int runTouchOutside(HeapPeerLink& link, const char* const heapName)
    {
        const mpcabi::heap::ClientHeap heap{heapName};
        prepareToCrash(link);
        const std::uintptr_t address = gOutsideAddress;
        const int value = readInt(mpcabi::detail::pointerFromAddress<const int>(address));
        std::fprintf(stderr, "read %d outside every heap window without a fault\n", value);
        return EXIT_FAILURE;
    }

    int run(const std::string& mode, HeapPeerLink& link, const char* const heapName)
    {
        if (mode == "fault-client")
        {
            return runFaultClient(link, heapName);
        }
        if (mode == "follow-growth")
        {
            return runFollowGrowth(link, heapName);
        }
        if (mode == "concurrent-touch")
        {
            return runConcurrentTouch(link, heapName);
        }
        if (mode == "free-new-segment")
        {
            return runFreeNewSegment(link, heapName);
        }
        if (mode == "c-follow-growth")
        {
            return runCFollowGrowth(link, heapName);
        }
        if (mode == "lazy-recovery")
        {
            return runLazyRecovery(link, heapName);
        }
        if (mode == "cannot-grow")
        {
            return runCannotGrow(heapName);
        }
        if (mode == "use-heap")
        {
            return runUseHeap(link, heapName);
        }
        if (mode == "create-paused")
        {
            return runCreatePaused(link, heapName);
        }
#if !defined(_WIN32)
        if (mode == "create-paused-non-atomic")
        {
            // As on a system without O_TMPFILE or /proc: the control object exists while the heap is built.
            mpcabi::os::detail::setPublicationModeForTest(mpcabi::os::detail::PublicationMode::NonAtomic);
            return runCreatePaused(link, heapName);
        }
#endif
#if defined(_WIN32)
        if (mode == "use-global-heap")
        {
            return runUseGlobalHeap(link, heapName);
        }
#endif
        if (mode == "touch-uncommitted")
        {
            return runTouchUncommitted(link, heapName);
        }
#if defined(MPCABI_LINUX_FAULT_BACKEND_SIGNAL)
        if (mode == "send-sigsegv")
        {
            return runSendSigsegv(link, heapName);
        }
        if (mode == "chain-previous")
        {
            return runChainPrevious(link, heapName);
        }
#endif
#if defined(MPCABI_LINUX_FAULT_BACKEND_USERFAULTFD)
        if (mode == "seccomp")
        {
            return runSeccomp(heapName);
        }
        if (mode == "mlockall")
        {
            return runMlockall(heapName);
        }
#endif
        if (mode == "touch-outside")
        {
            return runTouchOutside(link, heapName);
        }
        std::fprintf(stderr, "mpcabi_heap_peer: unknown mode %s\n", mode.c_str());
        return 2;
    }
} // namespace

int main(int argc, char** argv)
{
    if (argc != 4)
    {
        std::fprintf(stderr, "usage: mpcabi_heap_peer <mode> <block name> <heap name>\n");
        return 2;
    }
    const std::string mode{argv[1]};
    try
    {
        HeapPeerLink link{argv[2], mpcabi::thread::WaitWordSide::Opener};
        try
        {
            return run(mode, link, argv[3]);
        }
        catch (const std::exception& error)
        {
            std::fprintf(stderr, "mpcabi_heap_peer %s: %s\n", mode.c_str(), error.what());
            // The parent stops waiting for the next stage.
            static_cast<void>(mpcabi::test::publishStage(link.childStage, mpcabi::test::HeapPeerFailedStage));
            return EXIT_FAILURE;
        }
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "mpcabi_heap_peer %s: %s\n", mode.c_str(), error.what());
        return EXIT_FAILURE;
    }
}
