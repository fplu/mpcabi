// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements Windows shared_memory.cpp.

#include "../shared_memory_platform.hpp"

#include <mpcabi/detail/static_string.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_memory.hpp>

#include <windows.h>

namespace mpcabi::os
{
    namespace
    {
        using MapViewOfFile3Function = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, unsigned long long, SIZE_T, ULONG, ULONG,
                                                      void*, ULONG);
        using UnmapViewOfFile2Function = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);
        using NtQuerySectionFunction = LONG(NTAPI*)(HANDLE, int, void*, unsigned long, unsigned long*);

        struct SectionBasicInformation final
        {
            void* baseAddress;
            unsigned long allocationAttributes;
            LARGE_INTEGER maximumSize;
        };

        template <typename TFunction>
        TFunction kernelFunction(const char* const name) noexcept
        {
            const HMODULE kernelBase = ::GetModuleHandleA("KernelBase.dll");
            return (kernelBase == nullptr) ? nullptr : reinterpret_cast<TFunction>(::GetProcAddress(kernelBase, name));
        }

        void unmapMapping(void* const data, const bool preservePlaceholder) noexcept
        {
            if (preservePlaceholder)
            {
                const auto unmap = kernelFunction<UnmapViewOfFile2Function>("UnmapViewOfFile2");
                if (unmap != nullptr)
                {
                    static_cast<void>(unmap(::GetCurrentProcess(), data, MEM_PRESERVE_PLACEHOLDER));
                    return;
                }
            }
            static_cast<void>(::UnmapViewOfFile(data));
        }

        /// Builds a Windows local section name without dynamic allocation.
        mpcabi::detail::StaticString<192U> localName(const char* const name, const std::size_t size) noexcept
        {
            mpcabi::detail::StaticString<192U> result{};
            result.append("Local\\");
            result.append(name);
            result.append(".");
            result.appendUnsigned(static_cast<std::uint64_t>(size));
            return result;
        }

        /// Validates generic shared-memory open arguments.
        void validateOpenArguments(const char* const name, const std::size_t size)
        {
            if (!isValidObjectName(name))
            {
                throw Error{"invalid shared memory name"};
            }
            if (size == 0U)
            {
                throw Error{"shared memory size must be non-zero"};
            }
        }

        /// Splits a 64-bit byte count into Windows high and low size words.
        void splitSize(const std::size_t size, DWORD& high, DWORD& low) noexcept
        {
            const auto value = static_cast<unsigned long long>(size);
            high = static_cast<DWORD>((value >> 32U) & 0xffffffffULL);
            low = static_cast<DWORD>(value & 0xffffffffULL);
        }

        /// Opens or creates a Windows file-mapping section.
        HANDLE openMapping(const char* const sectionName, const std::size_t size, const SharedMemoryOpenMode mode,
                           bool& created)
        {
            created = false;
            if (mode == SharedMemoryOpenMode::OpenExisting)
            {
                HANDLE const mapping = ::OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, sectionName);
                if (mapping == nullptr)
                {
                    throwSystemError("OpenFileMappingA");
                }
                return mapping;
            }

            DWORD high = 0U;
            DWORD low = 0U;
            splitSize(size, high, low);
            HANDLE const mapping =
                ::CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, high, low, sectionName);
            if (mapping == nullptr)
            {
                throwSystemError("CreateFileMappingA");
            }
            const DWORD lastError = ::GetLastError();
            if ((mode == SharedMemoryOpenMode::CreateNew) && (lastError == ERROR_ALREADY_EXISTS))
            {
                static_cast<void>(::CloseHandle(mapping));
                throw Error{"shared memory object already exists"};
            }
            created = lastError != ERROR_ALREADY_EXISTS;
            return mapping;
        }

        /// The requested size is part of the Windows object name.
        void validateExactMappingSize(HANDLE const, const std::size_t) noexcept {}

        /// Maps a section, replacing a reserved placeholder for fixed-address mappings.
        void* mapMapping(HANDLE const mapping, const std::size_t size, void* const requestedAddress)
        {
            if (requestedAddress == nullptr)
            {
                void* const data = ::MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0U, 0U, size);
                if (data == nullptr)
                {
                    throwSystemError("MapViewOfFile");
                }
                return data;
            }

            const auto map = kernelFunction<MapViewOfFile3Function>("MapViewOfFile3");
            if (map == nullptr)
            {
                throw Error{"Windows placeholder mappings are unavailable"};
            }
            MEMORY_BASIC_INFORMATION information{};
            if (::VirtualQuery(requestedAddress, &information, sizeof(information)) == 0U)
            {
                throwSystemError("VirtualQuery placeholder");
            }
            if ((information.RegionSize > size) &&
                (::VirtualFree(requestedAddress, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == FALSE))
            {
                throwSystemError("VirtualFree split placeholder");
            }
            void* const data = map(mapping, ::GetCurrentProcess(), requestedAddress, 0U, size, MEM_REPLACE_PLACEHOLDER,
                                   PAGE_READWRITE, nullptr, 0U);
            if (data == nullptr)
            {
                throwSystemError("MapViewOfFile3");
            }
            return data;
        }
    } // namespace

    std::intptr_t invalidSharedMemoryNativeHandle() noexcept
    {
        return 0;
    }

    /// Creates one SharedMemory object from an already-open section.
    SharedMemory makePlatformSharedMemory(const char* const name, const std::size_t size, void* const requestedAddress,
                                          const SharedMemoryOpenMode mode)
    {
        validateOpenArguments(name, size);
        SharedMemory memory{};
        const auto sectionName = localName(name, size);
        bool created = false;
        HANDLE const mapping = openMapping(sectionName.c_str(), size, mode, created);
        if (!created)
        {
            try
            {
                validateExactMappingSize(mapping, size);
            }
            catch (...)
            {
                static_cast<void>(::CloseHandle(mapping));
                throw;
            }
        }
        void* data = nullptr;
        try
        {
            data = mapMapping(mapping, size, requestedAddress);
        }
        catch (...)
        {
            static_cast<void>(::CloseHandle(mapping));
            throw;
        }
        SharedMemoryAccess::initialize(memory, sectionName.c_str(), size, requestedAddress != nullptr ? 1 : 0,
                                       mapping, data, created);
        return memory;
    }

    /// \brief Implements close.
    void SharedMemory::close() noexcept
    {
        if (data_ != nullptr)
        {
            unmapMapping(data_, nativeHandle_ != 0);
            data_ = nullptr;
        }
        if (mappingHandle_ != nullptr)
        {
            static_cast<void>(::CloseHandle(static_cast<HANDLE>(mappingHandle_)));
            mappingHandle_ = nullptr;
        }
        nativeHandle_ = 0;
        size_ = 0U;
        unlinkOnClose_ = false;
    }

    /// \brief Implements mapSharedMemoryAtNoThrow.
    RawSharedMemoryMapping mapSharedMemoryAtNoThrow(const char* const name, const std::size_t size,
                                                    void* const requestedAddress) noexcept
    {
        RawSharedMemoryMapping mapping{nullptr, 0U, 0, nullptr};
        if ((name == nullptr) || (size == 0U) || (requestedAddress == nullptr) || (!isValidObjectName(name)))
        {
            return mapping;
        }
        HANDLE section = nullptr;
        try
        {
            const auto sectionName = localName(name, size);
            bool created = false;
            section = openMapping(sectionName.c_str(), size, SharedMemoryOpenMode::OpenExisting, created);
            void* const data = mapMapping(section, size, requestedAddress);
            mapping.data = data;
            mapping.size = size;
            mapping.nativeHandle = 1;
            mapping.mappingHandle = section;
            return mapping;
        }
        catch (...)
        {
            if (section != nullptr)
            {
                static_cast<void>(::CloseHandle(section));
            }
            return mapping;
        }
    }

    /// \brief Implements unmapSharedMemoryNoThrow.
    void unmapSharedMemoryNoThrow(RawSharedMemoryMapping& mapping) noexcept
    {
        if (mapping.data != nullptr)
        {
            unmapMapping(mapping.data, mapping.nativeHandle != 0);
            mapping.data = nullptr;
        }
        if (mapping.mappingHandle != nullptr)
        {
            static_cast<void>(::CloseHandle(static_cast<HANDLE>(mapping.mappingHandle)));
            mapping.mappingHandle = nullptr;
        }
        mapping.size = 0U;
        mapping.nativeHandle = 0;
    }

} // namespace mpcabi::os
