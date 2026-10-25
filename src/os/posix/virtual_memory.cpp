// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Address windows of both POSIX fault backends: inaccessible reservations, so a touch raises SIGSEGV. The userfaultfd
// backend makes a window read-write once it has registered it (attachFaultWindow); a touch before then faults
// instead of reading zeros.

#include "virtual_memory_posix.hpp"

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    bool restoreReservation(void* const address, const std::size_t bytes, const int protection) noexcept
    {
        return restorePosixReservation(address, bytes, protection);
    }

    VirtualAddressWindow VirtualAddressWindow::reserve(const std::size_t bytes, const std::size_t granuleBytes)
    {
        static_cast<void>(granuleBytes);
        return reservePosixVirtualAddressWindow(bytes);
    }

    VirtualAddressWindow VirtualAddressWindow::reserveAt(void* const requestedAddress, const std::size_t bytes,
                                                         const std::size_t granuleBytes)
    {
        static_cast<void>(granuleBytes);
        return reservePosixVirtualAddressWindowAt(requestedAddress, bytes);
    }

    void VirtualAddressWindow::close() noexcept
    {
        if (base_ != nullptr)
        {
            static_cast<void>(::munmap(base_, size_));
            base_ = nullptr;
            size_ = 0U;
        }
    }

    bool supportsAtomicSharedMappingReplacement() noexcept
    {
        return false;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
