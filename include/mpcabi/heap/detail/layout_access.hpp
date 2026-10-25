// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Pointer arithmetic over a mapped heap segment: its segment header, block headers and payloads.

#pragma once

#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/heap/detail/shared_structs.hpp>

namespace mpcabi::heap::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// `pointer` as bytes, for layout arithmetic.
    inline unsigned char* mutableBytes(void* const pointer) noexcept
    {
        return static_cast<unsigned char*>(pointer);
    }

    /// `pointer` as const bytes, for layout arithmetic.
    inline const unsigned char* constBytes(const void* const pointer) noexcept
    {
        return static_cast<const unsigned char*>(pointer);
    }

    /// The block header at segment-local `offset`; the segment initializer and the allocator keep block headers
    /// aligned.
    inline BlockHeader* blockAt(unsigned char* const segmentBase, const std::uint64_t offset) noexcept
    {
        return reinterpret_cast<BlockHeader*>(segmentBase + offset);
    }

    inline const BlockHeader* blockAt(const unsigned char* const segmentBase, const std::uint64_t offset) noexcept
    {
        return reinterpret_cast<const BlockHeader*>(segmentBase + offset);
    }

    /// The segment header at the start of a mapped segment.
    inline SegmentHeader* segmentAt(void* const segmentBase) noexcept
    {
        return reinterpret_cast<SegmentHeader*>(segmentBase);
    }

    inline SegmentHeader* segmentAt(unsigned char* const segmentBase) noexcept
    {
        return reinterpret_cast<SegmentHeader*>(segmentBase);
    }

    /// The block header right before `payload`.
    inline BlockHeader* blockBeforePayload(void* const payload) noexcept
    {
        return reinterpret_cast<BlockHeader*>(mutableBytes(payload) - sizeof(BlockHeader));
    }

    /// The payload right after `block`.
    inline void* payloadAfter(BlockHeader& block) noexcept
    {
        return static_cast<void*>(reinterpret_cast<unsigned char*>(&block) + sizeof(BlockHeader));
    }

    /// Returns a block's segment-local byte offset.
    inline std::uint64_t offsetOf(const unsigned char* const segmentBase, const BlockHeader& block) noexcept
    {
        return static_cast<std::uint64_t>(reinterpret_cast<const unsigned char*>(&block) - segmentBase);
    }

    /// blockAt() for a size_t offset.
    inline BlockHeader* blockFromOffset(unsigned char* const segmentBase, const std::size_t offset) noexcept
    {
        return reinterpret_cast<BlockHeader*>(segmentBase + offset);
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap::detail
