// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Windows placeholders: the reserved ranges that a VirtualAddressWindow owns and that fixed-address views replace.

#pragma once

#include <cstddef>
#include <mpcabi/config.hpp>
#include <windows.h>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    /// True when this Windows provides placeholders (VirtualAlloc2, MapViewOfFile3 and UnmapViewOfFile2, from
    /// Windows 10 1803 on).
    bool placeholdersAvailable() noexcept;

    /// Maps `bytes` of `section` read-write over [address, address + bytes), which must lie inside one placeholder.
    /// A placeholder that is exactly that range is replaced without a lock; otherwise the placeholder is first split
    /// at both ends under a process-wide lock. Throws nothing and allocates nothing, so the vectored exception handler
    /// may call it. Returns ERROR_SUCCESS and the view in `view`, or the Win32 error; on failure the range is still
    /// made of placeholders.
    DWORD mapPlaceholderView(HANDLE section, void* address, std::size_t bytes, void*& view) noexcept;

    /// Unmaps a view. A view that replaced a placeholder (`placeholder`) leaves the placeholder behind.
    void unmapView(void* view, bool placeholder) noexcept;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
