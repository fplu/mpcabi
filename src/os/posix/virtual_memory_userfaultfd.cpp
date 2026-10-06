// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements POSIX virtual memory for userfaultfd fault mapping.

#include "virtual_memory_posix.hpp"

namespace mpcabi::os
{

    /// \brief Implements reserve.
    VirtualAddressWindow VirtualAddressWindow::reserve(const std::size_t bytes)
    {
        return reservePosixVirtualAddressWindow(bytes, PROT_READ | PROT_WRITE);
    }

    /// \brief Implements reserveAt.
    VirtualAddressWindow VirtualAddressWindow::reserveAt(void* const requestedAddress, const std::size_t bytes)
    {
        return reservePosixVirtualAddressWindowAt(requestedAddress, bytes, PROT_READ | PROT_WRITE);
    }

    /// \brief Implements close.
    void VirtualAddressWindow::close() noexcept
    {
        if (base_ != nullptr)
        {
            static_cast<void>(::munmap(base_, size_));
            base_ = nullptr;
            size_ = 0U;
        }
    }

    /// \brief Implements supportsAtomicSharedMappingReplacement.
    bool supportsAtomicSharedMappingReplacement() noexcept
    {
        return false;
    }

} // namespace mpcabi::os
