// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Shared-memory layout of a heap: control block, segment headers and block headers. Used by mpcabi and its tests;
/// not part of the API.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/heap/limits.hpp>
#include <mpcabi/thread/shared_mutex.hpp>
#include <type_traits>

namespace mpcabi::heap::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// One shared-memory segment of a heap.
    struct SegmentRecord final
    {
        /// Non-zero when this table entry names a valid segment.
        std::atomic<std::uint32_t> active;

        /// Segment index inside the logical heap.
        std::uint32_t index;

        /// Segment byte size.
        std::uint64_t bytes;

        /// Equal to `index`. Segment object names are derived from the heap name and the index, never stored here.
        std::uint32_t objectId;

        /// First logical page index owned by this segment.
        std::uint32_t firstPageIndex;

        /// Number of committed pages covered by this segment.
        std::uint32_t pageCount;

        /// Non-zero once the segment range is committed and may be mapped by a fault resolver.
        std::atomic<std::uint32_t> committed;
    };

    /// Bytes of the header that starts every HeapControlBlock: laid out alike by every mpcabi build, configuration and
    /// data model, so an opener can check it before it relies on anything after it.
    constexpr std::size_t HeapControlHeaderBytes = 64U;

    /// Values of HeapControlBlock::initState.
    enum class HeapInitState : std::uint32_t
    {
        /// Nothing written yet: the control object is zero-filled.
        Empty = 0U,

        /// The creator is building the heap.
        Initializing = 1U,

        /// The heap is complete.
        Ready = 2U,

        /// The creator failed to build the heap.
        Failed = 3U
    };

    /// The heap directory at the start of the control object. The header (the fields before `lock`) records what the
    /// rest of the layout depends on: the creator's layout version, limits, data model and payload alignment.
    struct HeapControlBlock final
    {
        /// HeapControlMagic once the creator published the heap; never another value for a heap.
        std::atomic<std::uint64_t> magic;

        /// A HeapInitState; Ready is stored last, after `magic`.
        std::atomic<std::uint32_t> initState;

        /// HeapLayoutVersion of the creator.
        std::atomic<std::uint32_t> layoutVersion;

        /// Capacity of `segments` in the creator (its MPCABI_MAX_HEAP_SEGMENT_COUNT).
        std::uint32_t segmentCapacity;

        /// The creator's MPCABI_MAX_OBJECT_NAME_BYTES, which bounds the heap name and its derived object names.
        std::uint32_t objectNameBytes;

        /// The creator's DefaultAlignment: the alignment of every payload.
        std::uint32_t payloadAlignment;

        /// The creator's sizeof(HeapControlBlock).
        std::uint32_t controlBytes;

        /// The creator's sizeof(void*).
        std::uint32_t pointerBytes;

        /// Zero.
        std::uint32_t reserved0;

        /// Zero.
        std::array<std::uint64_t, 3U> reserved;

        /// Heap metadata lock. A process that dies holding it makes the next locker check the allocator: the heap
        /// recovers when the metadata is consistent and is retired otherwise.
        thread::SharedMutexWord lock;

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

    static_assert(std::atomic<std::uint32_t>::is_always_lock_free && std::atomic<std::uint64_t>::is_always_lock_free,
                  "heap metadata needs lock-free atomics");
    static_assert((sizeof(std::atomic<std::uint32_t>) == 4U) && (sizeof(std::atomic<std::uint64_t>) == 8U),
                  "heap metadata atomics must have the size of their value");
    static_assert(std::is_standard_layout<SegmentRecord>::value, "SegmentRecord must remain overlay-safe");
    static_assert(std::is_standard_layout<HeapControlBlock>::value, "HeapControlBlock must remain overlay-safe");

    // Every build lays out the header alike, whatever its limits and data model.
    static_assert(offsetof(HeapControlBlock, magic) == 0U, "heap control header layout");
    static_assert(offsetof(HeapControlBlock, initState) == 8U, "heap control header layout");
    static_assert(offsetof(HeapControlBlock, layoutVersion) == 12U, "heap control header layout");
    static_assert(offsetof(HeapControlBlock, segmentCapacity) == 16U, "heap control header layout");
    static_assert(offsetof(HeapControlBlock, objectNameBytes) == 20U, "heap control header layout");
    static_assert(offsetof(HeapControlBlock, payloadAlignment) == 24U, "heap control header layout");
    static_assert(offsetof(HeapControlBlock, controlBytes) == 28U, "heap control header layout");
    static_assert(offsetof(HeapControlBlock, pointerBytes) == 32U, "heap control header layout");
    static_assert(offsetof(HeapControlBlock, reserved0) == 36U, "heap control header layout");
    static_assert(offsetof(HeapControlBlock, reserved) == 40U, "heap control header layout");
    static_assert(offsetof(HeapControlBlock, lock) == HeapControlHeaderBytes, "the heap lock follows the header");

    /// Header at the start of every segment.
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

    /// Header of one block of a segment; the payload follows it.
    struct BlockHeader final
    {
        /// Initialization marker.
        std::uint64_t magic;

        /// Payload byte size available after this header; a multiple of DefaultAlignment.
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

        /// Zero; pads the header to 64 bytes, a multiple of DefaultAlignment.
        std::array<std::uint32_t, 3U> reserved;
    };

    static_assert(std::is_standard_layout<SegmentHeader>::value, "SegmentHeader must remain overlay-safe");
    static_assert(std::is_standard_layout<BlockHeader>::value, "BlockHeader must remain overlay-safe");

    // A payload starts right after its block header: with headers a multiple of DefaultAlignment long and the first one
    // at FirstBlockOffset, every payload is aligned.
    static_assert(sizeof(BlockHeader) == 64U, "BlockHeader is part of the heap layout");
    static_assert((sizeof(BlockHeader) % DefaultAlignment) == 0U, "block headers must keep payloads aligned");
    static_assert(FirstBlockOffset ==
                      (((sizeof(SegmentHeader) + DefaultAlignment - 1U) / DefaultAlignment) * DefaultAlignment),
                  "FirstBlockOffset is the segment header rounded up to DefaultAlignment");
    static_assert(((FirstBlockOffset + sizeof(BlockHeader)) % DefaultAlignment) == 0U,
                  "the first payload of a segment must be aligned");

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap::detail
