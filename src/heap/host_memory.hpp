// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Memory sizes of this host that heap sizes and base addresses follow, for SharedHeap and the C limit queries.
// Internal to mpcabi.

#pragma once

#include <cstddef>
#include <mpcabi/config.hpp>

namespace mpcabi::heap::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Page size of this host: heap sizes are multiples of it.
    std::size_t hostPageBytes() noexcept;

    /// Alignment of a heap base address: the allocation granularity on Windows (64 KiB), where a window is made of
    /// placeholders, the page size elsewhere.
    std::size_t hostBaseAlignment() noexcept;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap::detail
