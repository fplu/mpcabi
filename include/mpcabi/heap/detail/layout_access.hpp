// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Internal implementation helper. Not part of the public API.

#pragma once

#include <cstddef>
#include <cstdint>
#include <mpcabi/heap/shared_structs.hpp>

namespace mpcabi::heap::detail
{

    /// Returns a mutable byte pointer used for shared-segment layout arithmetic.
    inline unsigned char* mutableBytes(void* const pointer) noexcept
    {
        return static_cast<unsigned char*>(pointer);
    }

    /// Returns an immutable byte pointer used for shared-segment layout arithmetic.
    inline const unsigned char* constBytes(const void* const pointer) noexcept
    {
        return static_cast<const unsigned char*>(pointer);
    }

    /// Returns a block header from a segment-local byte offset.
    ///
    /// The segment initializer and allocator maintain alignment so that this overlay is valid for BlockHeader.
    inline BlockHeader* blockAt(unsigned char* const segmentBase, const std::uint64_t offset) noexcept
    {
        return reinterpret_cast<BlockHeader*>(segmentBase + offset);
    }

    /// Returns an immutable block header from a segment-local byte offset.
    inline const BlockHeader* blockAt(const unsigned char* const segmentBase, const std::uint64_t offset) noexcept
    {
        return reinterpret_cast<const BlockHeader*>(segmentBase + offset);
    }

    /// Returns the segment header stored at the start of a mapped heap segment.
    inline SegmentHeader* segmentAt(void* const segmentBase) noexcept
    {
        return reinterpret_cast<SegmentHeader*>(segmentBase);
    }

    /// Returns the segment header stored at the start of a mapped heap segment.
    inline SegmentHeader* segmentAt(unsigned char* const segmentBase) noexcept
    {
        return reinterpret_cast<SegmentHeader*>(segmentBase);
    }

    /// Returns the block header immediately preceding a user allocation payload.
    inline BlockHeader* blockBeforePayload(void* const payload) noexcept
    {
        return reinterpret_cast<BlockHeader*>(mutableBytes(payload) - sizeof(BlockHeader));
    }

    /// Returns the user payload address immediately after a block header.
    inline void* payloadAfter(BlockHeader& block) noexcept
    {
        return static_cast<void*>(reinterpret_cast<unsigned char*>(&block) + sizeof(BlockHeader));
    }

    /// Returns a block's segment-local byte offset.
    inline std::uint64_t offsetOf(const unsigned char* const segmentBase, const BlockHeader& block) noexcept
    {
        return static_cast<std::uint64_t>(reinterpret_cast<const unsigned char*>(&block) - segmentBase);
    }

    /// Returns a block header address from a known segment-local byte offset.
    inline BlockHeader* blockFromOffset(unsigned char* const segmentBase, const std::size_t offset) noexcept
    {
        return reinterpret_cast<BlockHeader*>(segmentBase + offset);
    }

} // namespace mpcabi::heap::detail
