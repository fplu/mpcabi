// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Shared-heap limits. The configurable ones come from <mpcabi/config.hpp>.

#pragma once

#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>

namespace mpcabi::heap
{
    MPCABI_BEGIN_NAMESPACE

    /// Most segments of one heap (MPCABI_MAX_HEAP_SEGMENT_COUNT).
    constexpr std::size_t MaxHeapSegmentCount = MPCABI_MAX_HEAP_SEGMENT_COUNT;

    /// Most bytes of a heap name, terminator included (MPCABI_MAX_OBJECT_NAME_BYTES).
    constexpr std::size_t MaxHeapNameBytes = MPCABI_MAX_OBJECT_NAME_BYTES;

    /// Longest heap name in characters, as for every name a caller gives mpcabi. The names of the heap's objects,
    /// "<name>.heap.control" and "<name>.heap.segment.<index>", may be longer: they are shared-object names
    /// (os::MaxSharedObjectNameBytes).
    constexpr std::size_t MaxHeapNameLength = MaxHeapNameBytes - 1U;

    /// Most heaps open in one process at a time (MPCABI_MAX_FAULT_MAPPED_HEAPS).
    constexpr std::size_t MaxFaultMappedHeaps = MPCABI_MAX_FAULT_MAPPED_HEAPS;

    /// Default HeapOptions::openTimeout, in milliseconds.
    constexpr std::uint32_t DefaultHeapOpenTimeoutMs = 5000U;

    /// Layout version of a heap's shared metadata: its control block, segment headers and block headers. Opening a heap
    /// of another version fails with HeapError ProtocolMismatch. 3: a 64-byte header that records the creator's
    /// limits, data model and payload alignment, and 64-byte block headers, so payloads are 16-byte aligned.
    constexpr std::uint32_t HeapLayoutVersion = 3U;

    /// Magic number of a heap control block.
    constexpr std::uint64_t HeapControlMagic = UINT64_C(0x4D50434845415031);

    /// Magic number of a heap segment.
    constexpr std::uint64_t HeapSegmentMagic = UINT64_C(0x4D50434853454731);

    /// Magic number of a heap block.
    constexpr std::uint64_t HeapBlockMagic = UINT64_C(0x4D504348424C4B31);

    /// Null segment-local metadata link value.
    constexpr std::uint64_t NullOffset = UINT64_C(0);

    /// Smallest heap segment size.
    constexpr std::size_t MinimumSegmentBytes = 4096U;

    /// Alignment of every payload that malloc and calloc return, on every platform: enough for every fundamental type
    /// and for 16-byte vector types.
    constexpr std::size_t DefaultAlignment = 16U;
    static_assert(DefaultAlignment >= alignof(std::max_align_t), "heap payloads must suit every fundamental type");

    /// Offset of the first block header from the start of a segment: the segment header rounded up to
    /// DefaultAlignment. Block headers are a multiple of DefaultAlignment long, so every payload is aligned.
    constexpr std::size_t FirstBlockOffset = 624U;

    /// Number of TLSF-style first-level segregated size classes per segment.
    constexpr std::size_t TlsfFirstLevelCount = 16U;

    /// Number of TLSF-style second-level subdivisions per first-level class.
    constexpr std::size_t TlsfSecondLevelCount = 4U;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap
