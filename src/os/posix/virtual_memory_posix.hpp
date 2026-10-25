// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// VirtualAddressWindow members shared by the two POSIX fault backends, which both reserve inaccessible windows.

#pragma once

#include "../error_platform.hpp"
#include "../virtual_memory_platform.hpp"

#include <cerrno>
#include <mpcabi/config.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/virtual_memory.hpp>
#include <sys/mman.h>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    /// Flags of every window reservation. MAP_NORESERVE keeps a window that the userfaultfd backend makes read-write
    /// off the commit limit.
    constexpr int PosixReservationFlags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;

    inline VirtualAddressWindow makeReservedPosixWindow(void* const base, const std::size_t bytes) noexcept
    {
        VirtualAddressWindow window{};
        VirtualAddressWindowAccess::initialize(window, base, bytes);
        return window;
    }

    inline VirtualAddressWindow reservePosixVirtualAddressWindow(const std::size_t bytes)
    {
        void* const base = ::mmap(nullptr, bytes, PROT_NONE, PosixReservationFlags, -1, 0);
        if (base == MAP_FAILED)
        {
            throwSystemError("mmap reserve");
        }
        return makeReservedPosixWindow(base, bytes);
    }

    inline VirtualAddressWindow reservePosixVirtualAddressWindowAt(void* const requestedAddress,
                                                                   const std::size_t bytes)
    {
        if (requestedAddress == nullptr)
        {
            throw Error{"cannot reserve a fixed null address", ErrorKind::InvalidArgument};
        }
#ifdef MAP_FIXED_NOREPLACE
        constexpr int fixedFlag = MAP_FIXED_NOREPLACE;
#else
        constexpr int fixedFlag = 0;
#endif
        void* const base = ::mmap(requestedAddress, bytes, PROT_NONE, PosixReservationFlags | fixedFlag, -1, 0);
        if (base == MAP_FAILED)
        {
            const int error = errno;
            // MAP_FIXED_NOREPLACE refuses a range that holds a mapping with EEXIST.
            throwSystemError("mmap reserve fixed", error,
                             (error == EEXIST) ? ErrorKind::AddressUnavailable : classifySystemError(error));
        }
        if (base != requestedAddress)
        {
            // A kernel without MAP_FIXED_NOREPLACE took the address as a hint and placed the range elsewhere.
            static_cast<void>(::munmap(base, bytes));
            throwSystemError("mmap reserve fixed", EEXIST, ErrorKind::AddressUnavailable);
        }
        return makeReservedPosixWindow(base, bytes);
    }

    inline bool restorePosixReservation(void* const address, const std::size_t bytes, const int protection) noexcept
    {
        return ::mmap(address, bytes, protection, PosixReservationFlags | MAP_FIXED, -1, 0) != MAP_FAILED;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
