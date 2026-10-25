// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "../error_platform.hpp"
#include "../virtual_memory_platform.hpp"
#include "placeholder.hpp"

#include <cstdint>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/virtual_memory.hpp>
#include <windows.h>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        using VirtualAlloc2Function = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
        using MapViewOfFile3Function = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, unsigned long long, SIZE_T, ULONG, ULONG,
                                                      void*, ULONG);
        using UnmapViewOfFile2Function = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

        /// The placeholder functions of KernelBase.dll; null on Windows before 10 1803.
        struct PlaceholderFunctions final
        {
            VirtualAlloc2Function virtualAlloc2;
            MapViewOfFile3Function mapViewOfFile3;
            UnmapViewOfFile2Function unmapViewOfFile2;
        };

        template <typename TFunction>
        TFunction kernelBaseFunction(const HMODULE kernelBase, const char* const name) noexcept
        {
            // Through void (*)(), which Clang's -Wcast-function-type-mismatch accepts as a generic function type.
            return (kernelBase == nullptr)
                       ? nullptr
                       : reinterpret_cast<TFunction>(reinterpret_cast<void (*)()>(::GetProcAddress(kernelBase, name)));
        }

        PlaceholderFunctions loadPlaceholderFunctions() noexcept
        {
            const HMODULE kernelBase = ::GetModuleHandleA("KernelBase.dll");
            return PlaceholderFunctions{kernelBaseFunction<VirtualAlloc2Function>(kernelBase, "VirtualAlloc2"),
                                        kernelBaseFunction<MapViewOfFile3Function>(kernelBase, "MapViewOfFile3"),
                                        kernelBaseFunction<UnmapViewOfFile2Function>(kernelBase, "UnmapViewOfFile2")};
        }

        /// Looked up once: a window is reserved before any view can replace part of it, so the vectored exception
        /// handler finds the functions cached and does not call the loader.
        const PlaceholderFunctions& placeholderFunctions() noexcept
        {
            static const PlaceholderFunctions functions = loadPlaceholderFunctions();
            return functions;
        }

        /// Serializes splitting a placeholder that is not yet exactly the range to map. A slim reader/writer lock needs
        /// no allocation and no initialization call, so the vectored exception handler can take it.
        SRWLOCK gSplitLock = SRWLOCK_INIT;

        bool isExactPlaceholder(const MEMORY_BASIC_INFORMATION& information, const void* const address,
                                const std::size_t bytes) noexcept
        {
            return (information.State == MEM_RESERVE) && (information.AllocationBase == address) &&
                   (information.BaseAddress == address) && (information.RegionSize == bytes);
        }

        /// Splits the placeholder that holds [address, address + bytes) so that exactly this range is one placeholder.
        /// The caller holds gSplitLock. The extent is read again under it, because another thread may have split the
        /// placeholder since the caller looked; splits start at the placeholder's own base, AllocationBase.
        DWORD splitPlaceholderLocked(void* const address, const std::size_t bytes) noexcept
        {
            MEMORY_BASIC_INFORMATION information{};
            if (::VirtualQuery(address, &information, sizeof(information)) == 0U)
            {
                return ::GetLastError();
            }
            if (isExactPlaceholder(information, address, bytes))
            {
                return ERROR_SUCCESS;
            }
            // RegionSize counts from the page of `address` to the end of the placeholder that holds it.
            if ((information.State != MEM_RESERVE) || (information.BaseAddress != address) ||
                (information.RegionSize < bytes))
            {
                return ERROR_INVALID_ADDRESS;
            }
            const std::uintptr_t start = mpcabi::detail::addressFromPointer(address);
            const std::uintptr_t placeholderBase = mpcabi::detail::addressFromPointer(information.AllocationBase);
            if ((start > placeholderBase) && (::VirtualFree(information.AllocationBase, start - placeholderBase,
                                                            MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == FALSE))
            {
                return ::GetLastError();
            }
            if ((information.RegionSize > bytes) &&
                (::VirtualFree(address, bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == FALSE))
            {
                return ::GetLastError();
            }
            return ERROR_SUCCESS;
        }

        /// Splits a fresh window into placeholders of `granuleBytes`; the last one may be smaller.
        DWORD splitIntoGranules(void* const base, const std::size_t bytes, const std::size_t granuleBytes) noexcept
        {
            auto* const start = static_cast<unsigned char*>(base);
            for (std::size_t offset = 0U; (bytes - offset) > granuleBytes; offset += granuleBytes)
            {
                if (::VirtualFree(start + offset, granuleBytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == FALSE)
                {
                    return ::GetLastError();
                }
            }
            return ERROR_SUCCESS;
        }

        /// Releases every placeholder of [base, base + bytes). Coalescing turns a split window back into one
        /// placeholder, which one release frees. Coalescing fails while a view is still mapped in the range: then each
        /// remaining placeholder is released at its own base and the views stay.
        void releasePlaceholders(void* const base, const std::size_t bytes) noexcept
        {
            if ((::VirtualFree(base, bytes, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS) != FALSE) &&
                (::VirtualFree(base, 0U, MEM_RELEASE) != FALSE))
            {
                return;
            }
            const std::uintptr_t start = mpcabi::detail::addressFromPointer(base);
            const std::uintptr_t end = start + bytes;
            std::uintptr_t current = start;
            while (current < end)
            {
                MEMORY_BASIC_INFORMATION information{};
                if (::VirtualQuery(mpcabi::detail::pointerFromAddress<void>(current), &information,
                                   sizeof(information)) == 0U)
                {
                    return;
                }
                const std::uintptr_t placeholderBase = mpcabi::detail::addressFromPointer(information.AllocationBase);
                if ((information.State == MEM_RESERVE) && (placeholderBase >= start) && (placeholderBase < end))
                {
                    static_cast<void>(::VirtualFree(information.AllocationBase, 0U, MEM_RELEASE));
                }
                const std::uintptr_t next =
                    mpcabi::detail::addressFromPointer(information.BaseAddress) + information.RegionSize;
                if (next <= current)
                {
                    return;
                }
                current = next;
            }
        }

        /// Reserves one placeholder of `bytes` at `address`, or anywhere for a null address.
        void* reservePlaceholder(void* const address, const std::size_t bytes)
        {
            const VirtualAlloc2Function allocate = placeholderFunctions().virtualAlloc2;
            if (allocate == nullptr)
            {
                throw Error{"Windows placeholder mappings are unavailable", ErrorKind::Unsupported};
            }
            void* const base = allocate(::GetCurrentProcess(), address, bytes, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                        PAGE_NOACCESS, nullptr, 0U);
            if (base == nullptr)
            {
                if (address == nullptr)
                {
                    throwSystemError("VirtualAlloc2 reserve");
                }
                // Whatever the cause (part of the range taken, a misaligned or out-of-range address), the requested
                // range cannot be had.
                throwSystemError("VirtualAlloc2 reserve fixed", static_cast<int>(::GetLastError()),
                                 ErrorKind::AddressUnavailable);
            }
            if ((address != nullptr) && (base != address))
            {
                static_cast<void>(::VirtualFree(base, 0U, MEM_RELEASE));
                throw Error{"VirtualAlloc2 returned the wrong fixed address", ErrorKind::AddressUnavailable};
            }
            return base;
        }

        VirtualAddressWindow makeWindow(void* const base, const std::size_t bytes, const std::size_t granuleBytes)
        {
            VirtualAddressWindow window{};
            VirtualAddressWindowAccess::initialize(window, base, bytes);
            if ((granuleBytes != 0U) && (granuleBytes < bytes))
            {
                const DWORD error = splitIntoGranules(base, bytes, granuleBytes);
                if (error != ERROR_SUCCESS)
                {
                    // Destroying `window` releases the placeholders split so far.
                    throwSystemError("VirtualFree split window", static_cast<int>(error),
                                     classifySystemError(static_cast<int>(error)));
                }
            }
            return window;
        }
    } // namespace

    bool placeholdersAvailable() noexcept
    {
        const PlaceholderFunctions& functions = placeholderFunctions();
        return (functions.virtualAlloc2 != nullptr) && (functions.mapViewOfFile3 != nullptr) &&
               (functions.unmapViewOfFile2 != nullptr);
    }

    DWORD mapPlaceholderView(HANDLE const section, void* const address, const std::size_t bytes, void*& view) noexcept
    {
        view = nullptr;
        const MapViewOfFile3Function map = placeholderFunctions().mapViewOfFile3;
        if (map == nullptr)
        {
            return ERROR_CALL_NOT_IMPLEMENTED;
        }
        MEMORY_BASIC_INFORMATION information{};
        if (::VirtualQuery(address, &information, sizeof(information)) == 0U)
        {
            return ::GetLastError();
        }
        // One caller at a time maps into a given range, so an exact placeholder cannot change before it is replaced.
        if (!isExactPlaceholder(information, address, bytes))
        {
            ::AcquireSRWLockExclusive(&gSplitLock);
            const DWORD error = splitPlaceholderLocked(address, bytes);
            ::ReleaseSRWLockExclusive(&gSplitLock);
            if (error != ERROR_SUCCESS)
            {
                return error;
            }
        }
        view = map(section, ::GetCurrentProcess(), address, 0U, bytes, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr,
                   0U);
        return (view == nullptr) ? ::GetLastError() : ERROR_SUCCESS;
    }

    void unmapView(void* const view, const bool placeholder) noexcept
    {
        const UnmapViewOfFile2Function unmap = placeholderFunctions().unmapViewOfFile2;
        if (placeholder && (unmap != nullptr))
        {
            static_cast<void>(unmap(::GetCurrentProcess(), view, MEM_PRESERVE_PLACEHOLDER));
            return;
        }
        static_cast<void>(::UnmapViewOfFile(view));
    }

    VirtualAddressWindow VirtualAddressWindow::reserve(const std::size_t bytes, const std::size_t granuleBytes)
    {
        return makeWindow(reservePlaceholder(nullptr, bytes), bytes, granuleBytes);
    }

    VirtualAddressWindow VirtualAddressWindow::reserveAt(void* const requestedAddress, const std::size_t bytes,
                                                         const std::size_t granuleBytes)
    {
        if (requestedAddress == nullptr)
        {
            throw Error{"cannot reserve a fixed null address", ErrorKind::InvalidArgument};
        }
        return makeWindow(reservePlaceholder(requestedAddress, bytes), bytes, granuleBytes);
    }

    void VirtualAddressWindow::close() noexcept
    {
        if (base_ != nullptr)
        {
            releasePlaceholders(base_, size_);
            base_ = nullptr;
            size_ = 0U;
        }
    }

    bool supportsAtomicSharedMappingReplacement() noexcept
    {
        return placeholdersAvailable();
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
