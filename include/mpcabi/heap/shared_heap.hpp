// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from shared_heap.hpp.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mpcabi/heap/error.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <mpcabi/heap/limits.hpp>
#include <mpcabi/heap/shared_structs.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/os/virtual_memory.hpp>
#include <mpcabi/thread/shared_sync.hpp>
#include <string>
#include <string_view>

namespace mpcabi::heap
{

    /// Fixed-address layout published by the owner process.
    struct SharedHeapFixedLayout final
    {
        /// Fixed virtual base address required by every process using raw heap pointers.
        void* baseAddress;

        /// Total virtual address range reserved by the heap.
        std::size_t reservedBytes;
    };

    /// Owns a process mapping of one fixed-address logical shared heap.
    class SharedHeap final
    {
      public:
        /// Creates an empty invalid heap handle.
        SharedHeap() noexcept;

        /// Releases mapped control and segment objects and unregisters any raw-pointer fault window.
        ~SharedHeap() noexcept;

        SharedHeap(const SharedHeap&) = delete;
        SharedHeap& operator=(const SharedHeap&) = delete;

        /// Moves a heap handle.
        SharedHeap(SharedHeap&& other) noexcept;

        /// Move-assigns a heap handle.
        SharedHeap& operator=(SharedHeap&& other) noexcept;

        /// Creates a new heap whose segments must map at fixed addresses.
        /// Fails when the control object already exists.
        static SharedHeap createNewAt(const char* name, std::size_t reservedBytes, std::size_t segmentBytes,
                                      std::size_t maxSegments, void* fixedBaseAddress);

        /// Creates a new heap whose segments must map at fixed addresses.
        /// Fails when the control object already exists.
        static SharedHeap createNewAt(std::string_view name, std::size_t reservedBytes, std::size_t segmentBytes,
                                      std::size_t maxSegments, void* fixedBaseAddress);

        /// Creates or opens a heap whose segments must map at fixed addresses.
        /// Prefer createNewAt for server/owner creation and openExistingServerHeapAt for client/proxy mapping.
        static SharedHeap createOrOpenAt(const char* name, std::size_t reservedBytes, std::size_t segmentBytes,
                                         std::size_t maxSegments, void* fixedBaseAddress);

        /// Creates or opens a heap whose segments must map at fixed addresses.
        /// Prefer createNewAt for server/owner creation and openExistingServerHeapAt for client/proxy mapping.
        static SharedHeap createOrOpenAt(std::string_view name, std::size_t reservedBytes, std::size_t segmentBytes,
                                         std::size_t maxSegments, void* fixedBaseAddress);

        /// Opens an existing server-owned heap and maps its segments at a requested fixed base address.
        static SharedHeap openExistingServerHeapAt(const char* name, void* fixedBaseAddress);

        /// Opens an existing server-owned heap and maps its segments at a requested fixed base address.
        static SharedHeap openExistingServerHeapAt(std::string_view name, void* fixedBaseAddress);

        /// Reads the fixed-address layout published by an existing server-owned heap.
        static SharedHeapFixedLayout fixedLayoutOfExistingServerHeap(const char* name);

        /// Reads the fixed-address layout published by an existing server-owned heap.
        static SharedHeapFixedLayout fixedLayoutOfExistingServerHeap(std::string_view name);

        /// Allocates memory from the shared heap.
        void* malloc(std::size_t bytes);

        /// Allocates zero-initialized memory from the shared heap.
        void* calloc(std::size_t count, std::size_t bytes);

        /// Releases memory allocated by this logical heap.
        void free(void* pointer) noexcept;

        /// Returns the logical heap name.
        const char* name() const noexcept;

        /// Returns the logical reserved size.
        std::size_t reservedBytes() const noexcept;

        /// Returns the configured segment size.
        std::size_t segmentBytes() const noexcept;

        /// Returns the active segment count.
        std::size_t segmentCount() const noexcept;

        /// Returns true when raw heap pointers may be shared with peers that mapped the same heap at the same
        /// addresses.
        bool supportsRawPointers() const noexcept;

        /// Returns true when this process owns the heap object lifetime and may grow the heap.
        bool ownsStorage() const noexcept;

        /// Returns true when the pointer belongs to a mapped segment of this heap.
        bool contains(const void* pointer) const noexcept;

        /// Returns the fixed base address used by raw-pointer mode, or nullptr for an invalid heap.
        void* fixedBaseAddress() const noexcept;

        /// Returns true when mapped allocator metadata satisfies basic structural invariants.
        bool checkInvariants() const noexcept;

      private:
        /// Creates a mapped heap handle from a control mapping.
        SharedHeap(const char* name, os::SharedMemory controlMemory, HeapControlBlock* control,
                   bool ownsStorage) noexcept;

        /// Validates heap creation parameters.
        static void validateCreateParameters(std::size_t reservedBytes, std::size_t segmentBytes,
                                             std::size_t maxSegments);

        /// Creates or opens a fixed-address heap through one shared implementation.
        static SharedHeap createAtImpl(const char* name, std::size_t reservedBytes, std::size_t segmentBytes,
                                       std::size_t maxSegments, void* fixedBaseAddress, bool createOnly);

        /// Initializes a newly-created control block when needed.
        void initializeControl(std::size_t reservedBytes, std::size_t segmentBytes, std::size_t maxSegments,
                               void* fixedBaseAddress);

        /// Registers the heap fault-mapping window and refreshes segment mappings.
        void activateFaultMappedHeap();

        /// Returns the exact address requested for a segment, or nullptr for relocatable mapping.
        void* segmentAddress(std::size_t index) const noexcept;

        /// Maps every segment listed in the control block.
        void refreshMappings();

        /// Creates and maps one additional segment under the heap lock.
        bool growLocked();

        /// Initializes a segment mapping when needed.
        static void initializeSegment(void* data, std::size_t bytes, std::size_t index) noexcept;

        /// Allocates from already mapped segments while the heap lock is held.
        void* allocateLocked(std::size_t bytes) noexcept;

        /// Allocates from one segment while the heap lock is held.
        static void* allocateFromSegment(void* data, std::size_t bytes) noexcept;

        /// Frees a pointer from one segment while the heap lock is held.
        static void freeInSegment(void* data, void* pointer) noexcept;

        /// Splits a free block when enough trailing space remains.
        static void splitBlock(unsigned char* base, BlockHeader& block, std::size_t requestedBytes) noexcept;

        /// Coalesces a free block with neighboring free blocks and returns the merged block.
        static BlockHeader& coalesce(unsigned char* base, BlockHeader& block) noexcept;

        /// Returns true when a pointer lies inside a mapped segment.
        bool containsInSegment(std::size_t index, const void* pointer) const noexcept;

        /// Logical heap name.
        std::array<char, MaxHeapNameBytes> name_;

        /// Shared-memory object containing the heap control block.
        os::SharedMemory controlMemory_;

        /// Mapped heap control block.
        HeapControlBlock* control_;

        /// True when this process owns the heap object lifetime and may create additional segments.
        bool ownsStorage_;

        /// Mapped heap segments.
        std::array<os::SharedMemory, MaxHeapSegmentCount> segments_;
    };

    /// Owns a server-side shared heap whose raw pointers are valid in every attached process.
    class ServerHeap final
    {
      public:
        /// Creates an invalid heap owner.
        ServerHeap() noexcept;

        /// Creates and owns a fixed-address shared heap.
        ServerHeap(const char* name, std::size_t reservedBytes, std::size_t segmentBytes,
                   std::size_t maxSegments = MaxHeapSegmentCount);

        /// Creates and owns a fixed-address shared heap.
        ServerHeap(std::string_view name, std::size_t reservedBytes, std::size_t segmentBytes,
                   std::size_t maxSegments = MaxHeapSegmentCount);

        ServerHeap(const ServerHeap&) = delete;
        ServerHeap& operator=(const ServerHeap&) = delete;
        ServerHeap(ServerHeap&& other) noexcept = default;
        ServerHeap& operator=(ServerHeap&& other) noexcept = default;

        /// Allocates memory from the owned heap.
        void* malloc(std::size_t bytes);

        /// Allocates zero-initialized memory from the owned heap.
        void* calloc(std::size_t count, std::size_t bytes);

        /// Releases memory from the owned heap.
        void free(void* pointer) noexcept;

        /// Returns the mapped heap object.
        SharedHeap& heap() noexcept;

        /// Returns the mapped heap object.
        const SharedHeap& heap() const noexcept;

      private:
        os::VirtualAddressWindow window_;
        FaultMappingGuard faultMapping_;
        SharedHeap heap_;
    };

    /// Opens a server-owned heap in a client/proxy process at the exact same address.
    class ClientHeap final
    {
      public:
        /// Creates an invalid client heap.
        ClientHeap() noexcept;

        /// Opens an existing fixed-address heap owned by a server.
        explicit ClientHeap(const char* name);

        /// Opens an existing fixed-address heap owned by a server.
        explicit ClientHeap(std::string_view name);

        ClientHeap(const ClientHeap&) = delete;
        ClientHeap& operator=(const ClientHeap&) = delete;
        ClientHeap(ClientHeap&& other) noexcept = default;
        ClientHeap& operator=(ClientHeap&& other) noexcept = default;

        /// Allocates memory from the opened heap.
        void* malloc(std::size_t bytes);

        /// Allocates zero-initialized memory from the opened heap.
        void* calloc(std::size_t count, std::size_t bytes);

        /// Releases memory from the opened heap.
        void free(void* pointer) noexcept;

        /// Returns the mapped heap object.
        SharedHeap& heap() noexcept;

        /// Returns the mapped heap object.
        const SharedHeap& heap() const noexcept;

      private:
        os::VirtualAddressWindow window_;
        FaultMappingGuard faultMapping_;
        SharedHeap heap_;
    };

    /// Allocates memory using malloc on a shared heap handle.
    void* malloc(SharedHeap& heap, std::size_t bytes);

    /// Allocates zero-initialized memory using calloc on a shared heap handle.
    void* calloc(SharedHeap& heap, std::size_t count, std::size_t bytes);

    /// Releases memory using free on a shared heap handle.
    void free(SharedHeap& heap, void* pointer) noexcept;

} // namespace mpcabi::heap
