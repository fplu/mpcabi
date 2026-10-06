// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from shared_structs.hpp.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mpcabi/heap/limits.hpp>
#include <mpcabi/thread/shared_sync.hpp>
#include <type_traits>

namespace mpcabi::heap
{

    /// Describes one shared-memory segment backing a logical heap.
    struct SegmentRecord final
    {
        /// True when this table entry names a valid segment.
        std::atomic<unsigned int> active;

        /// Segment index inside the logical heap.
        std::uint32_t index;

        /// Segment byte size.
        std::uint64_t bytes;

        /// Segment shared-memory object name. Kept once per segment; page metadata stores only ids.
        std::array<char, MaxHeapNameBytes> name;

        /// Segment object id used to derive the shared-memory object name from the heap name.
        std::uint32_t objectId;

        /// First logical page index owned by this segment.
        std::uint32_t firstPageIndex;

        /// Number of committed pages covered by this segment.
        std::uint32_t pageCount;

        /// Non-zero once the segment range is committed and may be mapped by a fault resolver.
        std::atomic<std::uint32_t> committed;
    };

    /// Stores the process-shared heap directory.
    struct HeapControlBlock final
    {
        /// Initialization marker.
        std::atomic<std::uint64_t> magic;

        /// Initialization state used to serialize construction across processes.
        std::atomic<std::uint32_t> initState;

        /// Heap layout version expected by this build.
        std::atomic<std::uint32_t> layoutVersion;

        /// Process-shared heap metadata lock.
        thread::SharedPriorityMutexWord lock;

        /// Maximum logical bytes that the heap may grow to.
        std::uint64_t reservedBytes;

        /// Requested size for newly created segments.
        std::uint64_t segmentBytes;

        /// Base virtual address requested for raw-pointer-compatible mapping.
        std::uint64_t fixedBaseAddress;

        /// Non-zero when every segment must be mapped at fixedBaseAddress plus its segment offset.
        std::uint32_t fixedAddressRequired;

        /// Logical page size used by the heap fault resolver.
        std::uint32_t pageBytes;

        /// Maximum number of segment records usable by this heap.
        std::uint32_t maxSegments;

        /// Current number of active segments.
        std::atomic<std::uint32_t> segmentCount;

        /// Segment metadata table.
        std::array<SegmentRecord, MaxHeapSegmentCount> segments;
    };

    /// Stores one shared-memory segment header.
    struct SegmentHeader final
    {
        /// Initialization marker.
        std::uint64_t magic;

        /// Segment index.
        std::uint32_t index;

        /// Reserved padding for stable layout.
        std::uint32_t reserved;

        /// Segment byte size.
        std::uint64_t bytes;

        /// First logical page index covered by this segment.
        std::uint32_t firstPageIndex;

        /// Number of pages covered by this segment.
        std::uint32_t pageCount;

        /// Offset of the first physical block header from the segment base.
        std::uint64_t firstBlockOffset;

        /// First-level bitmap for non-empty TLSF-style free lists.
        std::uint32_t firstLevelBitmap;

        /// Second-level bitmap per first-level class.
        std::array<std::uint32_t, TlsfFirstLevelCount> secondLevelBitmap;

        /// Free-list heads indexed by TLSF-style first and second level.
        std::array<std::array<std::uint64_t, TlsfSecondLevelCount>, TlsfFirstLevelCount> freeListHeads;
    };

    /// Stores one block header inside a shared heap segment.
    struct BlockHeader final
    {
        /// Initialization marker.
        std::uint64_t magic;

        /// Payload byte size available after this header.
        std::uint64_t payloadBytes;

        /// Previous block offset, or zero when there is no previous block.
        std::uint64_t previousOffset;

        /// Next block offset, or zero when there is no next block.
        std::uint64_t nextOffset;

        /// Previous block in the same free list, or zero when not linked.
        std::uint64_t previousFreeOffset;

        /// Next block in the same free list, or zero when not linked.
        std::uint64_t nextFreeOffset;

        /// Non-zero when the block is free.
        std::uint32_t free;

        /// Reserved padding for stable layout.
        std::uint32_t reserved;
    };

    static_assert(std::is_standard_layout<SegmentHeader>::value, "SegmentHeader must remain overlay-safe");
    static_assert(std::is_standard_layout<BlockHeader>::value, "BlockHeader must remain overlay-safe");

} // namespace mpcabi::heap
