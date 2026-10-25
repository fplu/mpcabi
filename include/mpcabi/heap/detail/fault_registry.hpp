// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// The process-wide registry of open heaps, which maps and unmaps every heap segment in a process, for the heaps'
/// own calls and for the fault backends alike. Used by mpcabi; not part of the API.

#pragma once

#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/detail/static_string.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_memory.hpp>

#if !defined(_WIN32)
#include <signal.h>
#endif

namespace mpcabi::heap::detail
{
    MPCABI_BEGIN_NAMESPACE

    struct HeapControlBlock;

    /// Geometry of a heap window, copied once from the heap's control block and validated; later code uses only this
    /// copy. The window is [base, base + reservedBytes), and segment i occupies [base + i * segmentBytes,
    /// base + (i + 1) * segmentBytes) for i < maxSegments, as far as it fits in the window.
    struct HeapGeometry final
    {
        std::uintptr_t base;
        std::size_t reservedBytes;
        std::size_t segmentBytes;
        std::size_t maxSegments;
    };

    /// Outcome of mapping one segment.
    enum class SegmentMapping : std::uint8_t
    {
        /// This call mapped the segment.
        Mapped,

        /// The segment was mapped in this process already.
        AlreadyMapped,

        /// The segment's record is not committed: the owner has not created it.
        NotCommitted,

        /// The index, or the segment's range, lies outside the window.
        OutOfWindow,

        /// The segment's record disagrees with the geometry (index, object id or size); nothing was mapped.
        Corrupt,

        /// The operating system refused the mapping; the error code says why. The range stays reserved.
        Failed
    };

    /// How an address relates to the heaps open in this process.
    enum class FaultAddressResolution : std::uint8_t
    {
        /// No open heap's window holds the address.
        NotInRegisteredHeap,

        /// A window holds it, but no committed segment does.
        NotCommitted,

        /// probeFaultAddress only: a committed segment holds it and this process has not mapped that segment.
        NotMapped,

        /// The segment that holds it was mapped in this process already.
        AlreadyMapped,

        /// resolveFaultAddress only: the segment that holds it has just been mapped.
        Mapped,

        /// The record of the segment that holds it failed validation; nothing was mapped.
        Corrupt,

        /// Mapping the segment that holds it failed.
        Failed
    };

    /// The fault backend running in this process.
    enum class FaultBackendMode : std::uint8_t
    {
        /// No reference is held, so no backend runs.
        NotRunning,

        /// The Windows vectored exception handler.
        VectoredExceptionHandler,

        /// The POSIX SIGSEGV hook.
        SignalHandler,

        /// userfaultfd in its plain mode, which also serves faults the kernel takes inside system calls.
        Userfaultfd,

        /// userfaultfd created with UFFD_USER_MODE_ONLY: a system call given memory of a segment this process has
        /// not mapped fails with EFAULT.
        UserfaultfdUserModeOnly
    };

    /// Text of an errno (POSIX) or GetLastError() (Windows) value for messages: strerror() on POSIX, "error <value>"
    /// on Windows.
    mpcabi::detail::StaticString<128U> systemErrorText(int code) noexcept;

    /// The backend running in this process.
    FaultBackendMode activeFaultBackendMode() noexcept;

    /// One reference on the process-wide fault backend (see FaultMappingGuard).
    class MPCABI_API FaultBackendReference final
    {
      public:
        /// Holds no reference.
        FaultBackendReference() noexcept;

        ~FaultBackendReference() noexcept;

        FaultBackendReference(const FaultBackendReference&) = delete;
        FaultBackendReference& operator=(const FaultBackendReference&) = delete;

        FaultBackendReference(FaultBackendReference&& other) noexcept;

        /// Drops this reference first.
        FaultBackendReference& operator=(FaultBackendReference&& other) noexcept;

        /// Takes a reference; the first one in the process installs the backend. Throws HeapError(OsError) naming
        /// the backend and the cause when it cannot be installed.
        static FaultBackendReference acquire();

      private:
        bool held_;
    };

#if !defined(_WIN32)
    /// Sets `signals` to every asynchronous signal: all but SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP and SIGSYS, which
    /// report a fault of the thread they are delivered to. Blocking one of those would turn its fault into a kill.
    void asynchronousSignals(sigset_t& signals) noexcept;
#endif

    /// Blocks every asynchronous signal of the calling thread while it lives (POSIX; nothing on Windows), so that no
    /// signal handler runs on a thread that holds a segment claim: a handler that touched that segment would wait for
    /// its own thread. Synchronous signals (SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGSYS) stay deliverable.
    class AsyncSignalBlock final
    {
      public:
        AsyncSignalBlock() noexcept;

        /// Restores the previous signal mask.
        ~AsyncSignalBlock() noexcept;

        AsyncSignalBlock(const AsyncSignalBlock&) = delete;
        AsyncSignalBlock& operator=(const AsyncSignalBlock&) = delete;

      private:
#if !defined(_WIN32)
        sigset_t previous_;
        bool active_;
#endif
    };

    struct RegistrySlot;

    /// The registration of one open heap in this process. It is the only mapper of the heap's segments here: the heap's
    /// calls go through ensureMapped, the fault backends through resolveFaultAddress, and the two wait for each other
    /// per segment.
    class HeapRegistration final
    {
      public:
        /// Holds no slot.
        HeapRegistration() noexcept;

        /// Ends the registration: waits for the fault handlers inside the slot, detaches the window from the backend
        /// (userfaultfd makes it inaccessible first), unmaps every segment view into an inaccessible reservation,
        /// and, for an owner, removes the names of the segments it created.
        ~HeapRegistration() noexcept;

        HeapRegistration(const HeapRegistration&) = delete;
        HeapRegistration& operator=(const HeapRegistration&) = delete;

        HeapRegistration(HeapRegistration&& other) noexcept;

        /// Ends this registration first.
        HeapRegistration& operator=(HeapRegistration&& other) noexcept;

        /// Takes a slot and attaches the window [geometry.base, geometry.base + geometry.reservedBytes) to the fault
        /// backend. The window is the heap's own reservation, so no two registrations overlap. Call it while holding
        /// a FaultBackendReference and before any segment view replaces part of the window. `control` must stay
        /// mapped until the registration ends; only its segment records are read. Segment object names are
        /// "<heapName>.heap.segment.<index>" in `objectNamespace`. Throws HeapError: Exhausted when
        /// MaxFaultMappedHeaps heaps are open in this process or the slot's segment table cannot be allocated,
        /// InvalidArgument for a null name or one the slot cannot hold, OsError when the backend refuses the window.
        static HeapRegistration create(const char* heapName, HeapControlBlock& control, const HeapGeometry& geometry,
                                       os::ObjectNamespace objectNamespace, bool owner);

        /// Maps committed segment `index` at its place in the window unless this process has mapped it. Waits without
        /// a bound while another thread or a fault handler maps it: a mapper always ends its claim. Claims the segment
        /// with asynchronous signals blocked. Failed sets `error` to the errno or GetLastError() value.
        SegmentMapping ensureMapped(std::size_t index, int& error) noexcept;

        /// True when segment `index` is mapped in this process.
        bool isMapped(std::size_t index) const noexcept;

        /// Owner growth, under the heap lock and inside an AsyncSignalBlock: claims the unmapped segment `index` for
        /// creation. False when it is mapped already or lies outside the window.
        bool claimForCreate(std::size_t index) noexcept;

        /// Ends a claimForCreate claim with the view of the segment this process created; the registration owns the
        /// view, and removes the segment's name when it ends.
        void adoptCreated(std::size_t index, os::RawSharedMemoryMapping mapping) noexcept;

        /// Ends a claimForCreate claim whose creation failed after the range was given back to the window.
        void abandonCreate(std::size_t index) noexcept;

        /// Tests only: unmaps segment `index` in this process, so the next touch goes through the fault backend. The
        /// range stays reserved and the segment keeps its name; on Windows this process keeps its section handle, so
        /// a segment that only this process holds survives. False when the segment is not mapped.
        bool forgetForTest(std::size_t index) noexcept;

        /// Tests only: forgetForTest, then removes the segment's name (POSIX) or closes this process's section handle
        /// (Windows), so the segment can be mapped again only while another process keeps it.
        bool destroyForTest(std::size_t index) noexcept;

      private:
        explicit HeapRegistration(RegistrySlot* slot) noexcept;

        /// Ends the registration (see the destructor).
        void reset() noexcept;

        RegistrySlot* slot_;
    };

    /// How `address` relates to the heaps open in this process, without mapping anything. Lock-free.
    MPCABI_API FaultAddressResolution probeFaultAddress(const void* address) noexcept;

    /// Called by the fault backends for a fault at `address`: maps the committed segment that holds it, or waits
    /// while another thread maps it. Takes no lock, allocates nothing and throws nothing; on Linux it calls only open,
    /// fstat, mmap, close and sched_yield, and on the userfaultfd backend, after a failed mapping, the userfaultfd
    /// ioctls, mprotect and mincore.
    FaultAddressResolution resolveFaultAddress(void* address) noexcept;

#if !defined(_WIN32)
    /// userfaultfd service only, for a fault at `address` that resolveFaultAddress could not resolve: makes the page
    /// of `address` (`pageBytes` long) inaccessible, so the thread the service then wakes faults again, now with
    /// SIGSEGV at its faulting instruction. The page is placed under the claim of the segment that holds it, so never
    /// inside a view: a segment mapped since is left alone, and a segment committed since is mapped instead. Calls only
    /// what resolveFaultAddress calls. False when the page could not be placed, so waking the thread would repeat the
    /// fault.
    MPCABI_API bool blockUnresolvedFault(void* address, std::size_t pageBytes) noexcept;
#endif

    /// Heaps registered in this process.
    MPCABI_API std::size_t registeredFaultMappedHeapCount() noexcept;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap::detail
