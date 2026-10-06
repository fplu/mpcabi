// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from limits.hpp.

#pragma once

#include <cstddef>
#include <cstdint>

namespace mpcabi::heap
{

    /// Maximum number of shared-memory segments in one logical heap.
    constexpr std::size_t MaxHeapSegmentCount = 32U;

    /// Maximum number of bytes in one heap name including the terminating null byte.
    constexpr std::size_t MaxHeapNameBytes = 96U;

    /// Magic value used to identify a shared heap control block.
    constexpr std::uint64_t HeapControlMagic = UINT64_C(0x4D50434845415031);

    /// Magic value used to identify a shared heap segment.
    constexpr std::uint64_t HeapSegmentMagic = UINT64_C(0x4D50434853454731);

    /// Magic value used to identify a heap block.
    constexpr std::uint64_t HeapBlockMagic = UINT64_C(0x4D504348424C4B31);

    /// Null segment-local metadata link value.
    constexpr std::uint64_t NullOffset = UINT64_C(0);

    /// Smallest supported heap segment size.
    constexpr std::size_t MinimumSegmentBytes = 4096U;

    /// Alignment used by the plain malloc-style API.
    constexpr std::size_t DefaultAlignment = alignof(std::max_align_t);

    /// Number of TLSF-style first-level segregated size classes per segment.
    constexpr std::size_t TlsfFirstLevelCount = 16U;

    /// Number of TLSF-style second-level subdivisions per first-level class.
    constexpr std::size_t TlsfSecondLevelCount = 4U;

} // namespace mpcabi::heap
