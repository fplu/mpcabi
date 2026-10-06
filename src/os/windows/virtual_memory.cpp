// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements virtual_memory.cpp.

#include "../virtual_memory_platform.hpp"

#include <mpcabi/os/error.hpp>
#include <mpcabi/os/virtual_memory.hpp>

#include <windows.h>

namespace mpcabi::os
{
    namespace
    {
        using VirtualAlloc2Function = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);

        VirtualAlloc2Function virtualAlloc2() noexcept
        {
            const HMODULE kernelBase = ::GetModuleHandleA("KernelBase.dll");
            return (kernelBase == nullptr)
                       ? nullptr
                       : reinterpret_cast<VirtualAlloc2Function>(::GetProcAddress(kernelBase, "VirtualAlloc2"));
        }

        void* reservePlaceholder(void* const address, const std::size_t bytes)
        {
            const VirtualAlloc2Function allocate = virtualAlloc2();
            if (allocate == nullptr)
            {
                throw Error{"Windows placeholder mappings are unavailable"};
            }
            void* const base = allocate(::GetCurrentProcess(), address, bytes, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                        PAGE_NOACCESS, nullptr, 0U);
            if (base == nullptr)
            {
                throwSystemError((address == nullptr) ? "VirtualAlloc2 reserve" : "VirtualAlloc2 reserve fixed");
            }
            if ((address != nullptr) && (base != address))
            {
                static_cast<void>(::VirtualFree(base, 0U, MEM_RELEASE));
                throw Error{"VirtualAlloc2 returned the wrong fixed address"};
            }
            return base;
        }
    } // namespace

    VirtualAddressWindow VirtualAddressWindow::reserve(const std::size_t bytes)
    {
        VirtualAddressWindow window{};
        VirtualAddressWindowAccess::initialize(window, reservePlaceholder(nullptr, bytes), bytes);
        return window;
    }

    VirtualAddressWindow VirtualAddressWindow::reserveAt(void* const requestedAddress, const std::size_t bytes)
    {
        if (requestedAddress == nullptr)
        {
            throw Error{"cannot reserve a fixed null address"};
        }
        VirtualAddressWindow window{};
        VirtualAddressWindowAccess::initialize(window, reservePlaceholder(requestedAddress, bytes), bytes);
        return window;
    }

    void VirtualAddressWindow::close() noexcept
    {
        if (base_ != nullptr)
        {
            if (::VirtualFree(base_, size_, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS) == FALSE)
            {
                static_cast<void>(::VirtualFree(base_, 0U, MEM_RELEASE));
            }
            base_ = nullptr;
            size_ = 0U;
        }
    }

    bool supportsAtomicSharedMappingReplacement() noexcept
    {
        return virtualAlloc2() != nullptr;
    }

} // namespace mpcabi::os
