// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from allocator_algorithm.hpp.

#pragma once

#include <cstddef>
#include <mpcabi/heap/shared_structs.hpp>

namespace mpcabi::heap
{

    /// Describes one already-mapped segment passed to the allocation algorithm.
    struct AllocatorSegmentView final
    {
        /// Process-local base address of the mapped segment.
        void* base;

        /// Total mapped byte size of the segment.
        std::size_t bytes;

        /// Logical segment index in the shared heap.
        std::size_t index;
    };

    /// Describes an allocation request inside one segment.
    struct AllocatorRequest final
    {
        /// Requested usable payload byte count.
        std::size_t bytes;

        /// Required power-of-two payload alignment.
        std::size_t alignment;
    };

    /// Describes the result of an allocation attempt inside one segment.
    struct AllocatorResult final
    {
        /// Process-local payload pointer, or nullptr when the segment is exhausted.
        void* pointer;

        /// Segment-local payload byte position when allocation succeeds.
        std::size_t segmentOffset;
    };

    /// Documents the stable allocator-algorithm boundary.
    ///
    /// The concrete algorithm is internal to the heap target. Replacements must preserve the segment/request/result
    /// contract documented in src/heap/allocator_algorithm/README.md.
    struct AllocatorAlgorithmContract final
    {
        /// Minimum required payload alignment for the current public heap API.
        static constexpr std::size_t RequiredAlignment = DefaultAlignment;
    };

} // namespace mpcabi::heap
