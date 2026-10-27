// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Fixed-address shared heaps whose raw pointers are valid in every process that maps them.

#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/heap/error.hpp>
#include <mpcabi/heap/limits.hpp>
#include <mpcabi/os/name.hpp>
#include <string_view>

namespace mpcabi::heap::detail
{
    MPCABI_BEGIN_NAMESPACE

    struct HeapCApi;
    struct HeapState;
    struct HeapTestAccess;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap::detail

namespace mpcabi::heap
{
    MPCABI_BEGIN_NAMESPACE

    /// Namespace, permissions and placement of a heap's objects: the options of ServerHeap and ClientHeap.
    struct HeapOptions final
    {
        /// Windows namespace and SDDL, POSIX mode of every object the owner creates for the heap: the control object,
        /// the segments and the lock. Openers must use the same namespace and ignore the rest. The SDDL string is
        /// copied.
        os::ObjectAccess access{};

        /// ServerHeap: base of the heap window, a multiple of 64 KiB on Windows and of the page size elsewhere; null
        /// lets the operating system choose. ClientHeap: null takes the owner's base; another value must equal it.
        void* fixedBaseAddress = nullptr;

        /// ClientHeap on Windows: longest wait for an owner that is still creating the heap. POSIX never waits.
        std::chrono::milliseconds openTimeout{DefaultHeapOpenTimeoutMs};
    };

    /// A shared heap mapped into this process: a window of reservedBytes() at fixedBaseAddress(), the same address in
    /// every process that maps the heap, and the segments in it.
    ///
    /// The heap holds a reference on the process-wide fault backend, owns its window and registers it before any
    /// segment is mapped; the registration maps every segment of the heap in this process. Segment i lives at
    /// fixedBaseAddress() + i * segmentBytes(). A segment the owner adds after this process opened the heap is mapped
    /// on the first touch from user-mode code, by refresh(), and by malloc, calloc and free.
    /// \par Thread safety
    /// Several threads may use one heap at once, also through the ServerHeap or ClientHeap that holds it; destruction
    /// and assignment must not overlap another call.
    /// \par Lifetime
    /// Pointers into the heap stay valid in this process until the handle is destroyed or assigned to.
    /// \par Trust
    /// Every process that maps the heap can write all of it: mpcabi validates its own metadata, never the payloads
    /// ("SECURITY.md, Trust model").
    /// \snippet sharp_bits.cpp malloc-fix
    class SharedHeap final
    {
      public:
        /// Creates an empty handle.
        MPCABI_API SharedHeap() noexcept;

        /// Closes the heap in this order: the lock handle; the registration, which detaches the window from the fault
        /// backend, turns every segment view into an inaccessible reservation and, in the owner, removes the segment
        /// names; the owner's control name; the control mapping; the window; the backend reference.
        MPCABI_API ~SharedHeap() noexcept;

        SharedHeap(const SharedHeap&) = delete;
        SharedHeap& operator=(const SharedHeap&) = delete;

        /// Takes the other's heap; the other handle is empty afterwards.
        MPCABI_API SharedHeap(SharedHeap&& other) noexcept;

        /// Closes this heap, as the destructor does, before taking the other's.
        MPCABI_API SharedHeap& operator=(SharedHeap&& other) noexcept;

        /// Allocates `bytes` bytes aligned to DefaultAlignment in one segment; the owner adds a segment when none has
        /// room. On failure it returns nullptr and sets the last error: InvalidArgument for 0 bytes, more than
        /// maxAllocationBytes() or an empty handle; Exhausted when no segment has room and none can be added, which an
        /// opener never does; Abandoned for a retired heap (a process died inside a heap operation and the heap could
        /// not be kept, or its metadata failed validation); ProtocolMismatch for heap metadata that fails validation
        /// now, which retires the heap for every process; OsError, or Exhausted when space ran out, for a segment that
        /// could not be mapped or created. Success leaves the last error as it was.
        [[nodiscard]] MPCABI_API void* malloc(std::size_t bytes) noexcept;

        /// malloc(count * bytes), zero-filled; InvalidArgument when the product overflows.
        [[nodiscard]] MPCABI_API void* calloc(std::size_t count, std::size_t bytes) noexcept;

        /// Releases memory allocated by this logical heap, in any process; maps the pointer's segment first when this
        /// process has not mapped it. Null is ignored. Sets the last error and frees nothing for a pointer outside the
        /// committed segments or an empty handle (InvalidArgument), a segment that could not be mapped (OsError) and a
        /// retired heap (Abandoned).
        /// Any other pointer that is not a live allocation is undefined behaviour: free notices the simple cases, no
        /// block header before the pointer or a block that is free already, and reports them as InvalidArgument
        /// without changing anything. Heap metadata that failed validation retires the heap for every process
        /// (ProtocolMismatch).
        MPCABI_API void free(void* pointer) noexcept;

        /// Maps every segment the owner has added that this process has not mapped yet. Call it before passing heap
        /// memory from another process to system calls: only the userfaultfd backend in its privileged mode maps a
        /// segment inside one. False with the last error set (OsError, or ProtocolMismatch for heap metadata that
        /// failed validation) when a segment cannot be mapped.
        [[nodiscard]] MPCABI_API bool refresh() noexcept;

        /// True for a heap handle that maps a heap; false for an empty or moved-from one.
        [[nodiscard]] MPCABI_API bool valid() const noexcept;

        MPCABI_API const char* name() const noexcept;

        MPCABI_API std::size_t reservedBytes() const noexcept;

        MPCABI_API std::size_t segmentBytes() const noexcept;

        /// Segments the heap has, mapped in this process or not; never more than segmentCapacity(), whatever count a
        /// peer writes.
        MPCABI_API std::size_t segmentCount() const noexcept;

        /// Most segments the heap can have: the whole segments its window holds, at most the maxSegments it was
        /// created with.
        MPCABI_API std::size_t segmentCapacity() const noexcept;

        /// Largest size malloc accepts: one allocation never spans segments, so it is what an empty segment holds,
        /// segmentBytes() - FirstBlockOffset - 64 bytes of block header.
        MPCABI_API std::size_t maxAllocationBytes() const noexcept;

        /// Returns true when this process owns the heap object lifetime and may grow the heap.
        MPCABI_API bool ownsStorage() const noexcept;

        /// True when the pointer lies in a committed segment of this heap, mapped in this process or not. Lock-free;
        /// reads only the validated geometry and the segment records.
        MPCABI_API bool contains(const void* pointer) const noexcept;

        /// Returns the fixed base address of the heap window, or nullptr for an invalid heap.
        MPCABI_API void* fixedBaseAddress() const noexcept;

        /// Returns true when the control block and the segments mapped in this process satisfy the allocator
        /// invariants: block chains, free lists and bitmaps agree, no two free blocks are adjacent, and every block
        /// header and payload is aligned to DefaultAlignment. It reads without the heap lock: call it while no process
        /// changes the heap.
        MPCABI_API bool checkInvariants() const noexcept;

      private:
        friend class ServerHeap;
        friend class ClientHeap;
        friend struct detail::HeapCApi;
        friend struct detail::HeapTestAccess;

        /// See ServerHeap(const char*, ...).
        static SharedHeap create(const char* name, std::size_t reservedBytes, std::size_t segmentBytes,
                                 std::size_t maxSegments, const HeapOptions& options);

        /// See ClientHeap(const char*, ...).
        static SharedHeap open(const char* name, const HeapOptions& options);

        /// free, for mpcabi_heap_free's status: false, with the last error set, when it freed nothing because of an
        /// error; true otherwise, also for null.
        bool tryFree(void* pointer) noexcept;

        /// Takes a heap that the factories built completely.
        explicit SharedHeap(std::unique_ptr<detail::HeapState> state) noexcept;

        /// Null for an empty or moved-from handle.
        std::unique_ptr<detail::HeapState> state_;
    };

    /// Creates a heap and owns it: this process alone adds segments.
    /// \snippet heap_proxy/peer.cpp owner-main
    class ServerHeap final
    {
      public:
        /// Creates an invalid heap owner.
        MPCABI_API ServerHeap() noexcept;

        /// Creates heap `name` and makes this process its owner: reserves a window of `reservedBytes` at
        /// options.fixedBaseAddress, or where the operating system chooses, then creates the control object and segment
        /// 0, of `segmentBytes`, in it; the heap can grow to `maxSegments` segments as far as the window holds them.
        /// The name, the sizes and the base are checked before anything is reserved. Throws HeapError only:
        /// InvalidName; InvalidArgument for the sizes or a base that is misaligned or whose window would pass the end
        /// of the address space; Exhausted when MaxFaultMappedHeaps heaps are open in this process or no space is left
        /// for the objects; OsError naming the object when the fault backend is unavailable, the base address is taken
        /// or the name is in use. A name stays in use on Windows while any process has the heap open, and on Linux
        /// after an owner crashed, until `/dev/shm/<name>.heap.*` are removed.
        MPCABI_API ServerHeap(const char* name, std::size_t reservedBytes, std::size_t segmentBytes,
                              std::size_t maxSegments = MaxHeapSegmentCount, const HeapOptions& options = {});

        /// As ServerHeap(const char*, ...).
        MPCABI_API ServerHeap(std::string_view name, std::size_t reservedBytes, std::size_t segmentBytes,
                              std::size_t maxSegments = MaxHeapSegmentCount, const HeapOptions& options = {});

        ServerHeap(const ServerHeap&) = delete;
        ServerHeap& operator=(const ServerHeap&) = delete;
        ServerHeap(ServerHeap&& other) noexcept = default;

        /// Closes this heap before taking the other's.
        ServerHeap& operator=(ServerHeap&& other) noexcept = default;

        /// SharedHeap::malloc.
        [[nodiscard]] MPCABI_API void* malloc(std::size_t bytes) noexcept;

        /// SharedHeap::calloc.
        [[nodiscard]] MPCABI_API void* calloc(std::size_t count, std::size_t bytes) noexcept;

        /// SharedHeap::free.
        MPCABI_API void free(void* pointer) noexcept;

        /// SharedHeap::refresh.
        [[nodiscard]] MPCABI_API bool refresh() noexcept;

        MPCABI_API SharedHeap& heap() noexcept;

        MPCABI_API const SharedHeap& heap() const noexcept;

      private:
        SharedHeap heap_;
    };

    /// Opens a heap that another process owns, at the owner's address.
    /// \snippet tutorial/client.cpp open-heap
    class ClientHeap final
    {
      public:
        /// Creates an invalid client heap.
        MPCABI_API ClientHeap() noexcept;

        /// Opens heap `name`, which another process created, at the base its owner published, and maps every committed
        /// segment. An owner that is still creating the heap is waited for at most options.openTimeout on Windows;
        /// POSIX publishes a heap only once it is complete, so until then it does not exist, or, on a system without
        /// atomic publication (no /proc), it fails at once with Timeout. The control block's header (layout version,
        /// data model, limits, payload alignment) and then the published geometry are validated before anything is
        /// reserved, and the window, the registration and every mapping use only that copy. The control object is
        /// mapped again once the window is reserved, so that mapping never takes the heap's range; the geometry must
        /// not have changed in between. Throws HeapError only: InvalidName; ProtocolMismatch naming the field and both
        /// values for a heap of another layout version, data model or MPCABI_MAX_* limit, naming the field for an
        /// invalid or changed geometry or another base, and for an object under the heap's name that is not an mpcabi
        /// heap; Timeout when the owner is still creating the heap; Abandoned when it died while creating it (Windows);
        /// RuntimeError when it failed to create it; OsError naming the object when the heap does not exist, the fault
        /// backend is unavailable or the base address is taken in this process.
        MPCABI_API explicit ClientHeap(const char* name, const HeapOptions& options = {});

        /// As ClientHeap(const char*, ...).
        MPCABI_API explicit ClientHeap(std::string_view name, const HeapOptions& options = {});

        ClientHeap(const ClientHeap&) = delete;
        ClientHeap& operator=(const ClientHeap&) = delete;
        ClientHeap(ClientHeap&& other) noexcept = default;

        /// Closes this heap before taking the other's.
        ClientHeap& operator=(ClientHeap&& other) noexcept = default;

        /// SharedHeap::malloc; never adds a segment.
        [[nodiscard]] MPCABI_API void* malloc(std::size_t bytes) noexcept;

        /// SharedHeap::calloc; never adds a segment.
        [[nodiscard]] MPCABI_API void* calloc(std::size_t count, std::size_t bytes) noexcept;

        /// SharedHeap::free.
        MPCABI_API void free(void* pointer) noexcept;

        /// SharedHeap::refresh.
        [[nodiscard]] MPCABI_API bool refresh() noexcept;

        MPCABI_API SharedHeap& heap() noexcept;

        MPCABI_API const SharedHeap& heap() const noexcept;

      private:
        SharedHeap heap_;
    };

    /// SharedHeap::malloc.
    [[nodiscard]] MPCABI_API void* malloc(SharedHeap& heap, std::size_t bytes) noexcept;

    /// SharedHeap::calloc.
    [[nodiscard]] MPCABI_API void* calloc(SharedHeap& heap, std::size_t count, std::size_t bytes) noexcept;

    /// SharedHeap::free.
    MPCABI_API void free(SharedHeap& heap, void* pointer) noexcept;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap
