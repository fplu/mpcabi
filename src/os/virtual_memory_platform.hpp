// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <mpcabi/os/virtual_memory.hpp>

namespace mpcabi::os
{

    /// Grants implementation helpers controlled access to VirtualAddressWindow internals.
    struct VirtualAddressWindowAccess final
    {
        static void initialize(VirtualAddressWindow& window, void* base, std::size_t size) noexcept;
        static void reset(VirtualAddressWindow& window) noexcept;
    };

} // namespace mpcabi::os
