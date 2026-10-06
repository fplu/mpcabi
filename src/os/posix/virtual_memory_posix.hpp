// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#pragma once

#include "../virtual_memory_platform.hpp"

#include <cerrno>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/virtual_memory.hpp>
#include <sys/mman.h>

namespace mpcabi::os
{

    inline VirtualAddressWindow makeReservedPosixWindow(void* const base, const std::size_t bytes) noexcept
    {
        VirtualAddressWindow window{};
        VirtualAddressWindowAccess::initialize(window, base, bytes);
        return window;
    }

    inline VirtualAddressWindow reservePosixVirtualAddressWindow(const std::size_t bytes, const int protection)
    {
        void* const base = ::mmap(nullptr, bytes, protection, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED)
        {
            throwSystemError("mmap reserve");
        }
        return makeReservedPosixWindow(base, bytes);
    }

    inline VirtualAddressWindow reservePosixVirtualAddressWindowAt(void* const requestedAddress,
                                                                  const std::size_t bytes, const int protection)
    {
        if (requestedAddress == nullptr)
        {
            throwSystemError("mmap reserve fixed null");
        }
#ifdef MAP_FIXED_NOREPLACE
        constexpr int fixedFlag = MAP_FIXED_NOREPLACE;
#else
        constexpr int fixedFlag = 0;
#endif
        void* const base = ::mmap(requestedAddress, bytes, protection, MAP_PRIVATE | MAP_ANONYMOUS | fixedFlag, -1, 0);
        if (base == MAP_FAILED)
        {
            throwSystemError("mmap reserve fixed");
        }
        if (base != requestedAddress)
        {
            static_cast<void>(::munmap(base, bytes));
            errno = EEXIST;
            throwSystemError("mmap reserve fixed mismatch");
        }
        return makeReservedPosixWindow(base, bytes);
    }

} // namespace mpcabi::os
