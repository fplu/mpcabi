// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "virtual_memory_platform.hpp"

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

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

    VirtualAddressWindow::VirtualAddressWindow() noexcept : base_{nullptr}, size_{0U} {}

    VirtualAddressWindow::~VirtualAddressWindow() noexcept
    {
        close();
    }

    VirtualAddressWindow::VirtualAddressWindow(VirtualAddressWindow&& other) noexcept
        : base_{other.base_}, size_{other.size_}
    {
        VirtualAddressWindowAccess::reset(other);
    }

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

    void* VirtualAddressWindow::base() noexcept
    {
        return base_;
    }

    const void* VirtualAddressWindow::base() const noexcept
    {
        return base_;
    }

    std::size_t VirtualAddressWindow::size() const noexcept
    {
        return size_;
    }

    bool VirtualAddressWindow::valid() const noexcept
    {
        return base_ != nullptr;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
