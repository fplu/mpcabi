// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements platform-independent VirtualAddressWindow members.

#include "virtual_memory_platform.hpp"

namespace mpcabi::os
{

    void VirtualAddressWindowAccess::initialize(VirtualAddressWindow& window, void* const base,
                                                const std::size_t size) noexcept
    {
        window.base_ = base;
        window.size_ = size;
    }

    void VirtualAddressWindowAccess::reset(VirtualAddressWindow& window) noexcept
    {
        window.base_ = nullptr;
        window.size_ = 0U;
    }

    /// \brief Implements VirtualAddressWindow::VirtualAddressWindow.
    VirtualAddressWindow::VirtualAddressWindow() noexcept : base_{nullptr}, size_{0U} {}

    /// \brief Implements VirtualAddressWindow::VirtualAddressWindow.
    VirtualAddressWindow::~VirtualAddressWindow() noexcept
    {
        close();
    }

    /// \brief Implements VirtualAddressWindow::VirtualAddressWindow.
    VirtualAddressWindow::VirtualAddressWindow(VirtualAddressWindow&& other) noexcept
        : base_{other.base_}, size_{other.size_}
    {
        VirtualAddressWindowAccess::reset(other);
    }

    /// \brief Implements VirtualAddressWindow assignment operator.
    VirtualAddressWindow& VirtualAddressWindow::operator=(VirtualAddressWindow&& other) noexcept
    {
        if (this != &other)
        {
            close();
            base_ = other.base_;
            size_ = other.size_;
            VirtualAddressWindowAccess::reset(other);
        }
        return *this;
    }

    /// \brief Implements base.
    void* VirtualAddressWindow::base() noexcept
    {
        return base_;
    }

    /// \brief Implements base.
    const void* VirtualAddressWindow::base() const noexcept
    {
        return base_;
    }

    /// \brief Implements size.
    std::size_t VirtualAddressWindow::size() const noexcept
    {
        return size_;
    }

    /// \brief Implements valid.
    bool VirtualAddressWindow::valid() const noexcept
    {
        return base_ != nullptr;
    }

} // namespace mpcabi::os
