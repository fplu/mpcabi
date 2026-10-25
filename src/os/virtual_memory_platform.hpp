// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <mpcabi/config.hpp>
#include <mpcabi/os/virtual_memory.hpp>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    /// Grants implementation helpers controlled access to VirtualAddressWindow internals.
    struct VirtualAddressWindowAccess final
    {
        static void initialize(VirtualAddressWindow& window, void* base, std::size_t size) noexcept;
        static void reset(VirtualAddressWindow& window) noexcept;
    };

#if !defined(_WIN32)
    /// Replaces [address, address + bytes) with a fresh reservation of `protection` (MAP_PRIVATE | MAP_ANONYMOUS |
    /// MAP_FIXED | MAP_NORESERVE): the POSIX counterpart of leaving a Windows placeholder behind a view. One mmap
    /// call, so a signal handler may use it. False when mmap failed; the range may then be unmapped.
    bool restoreReservation(void* address, std::size_t bytes, int protection) noexcept;
#endif

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
