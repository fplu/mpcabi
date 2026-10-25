// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "../error_platform.hpp"
#include "../shared_memory_platform.hpp"
#include "kernel_object.hpp"
#include "placeholder.hpp"

#include <mpcabi/detail/static_string.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <string>
#include <windows.h>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        /// Splits a 64-bit byte count into Windows high and low size words.
        void splitSize(const std::size_t size, DWORD& high, DWORD& low) noexcept
        {
            const auto value = static_cast<unsigned long long>(size);
            high = static_cast<DWORD>((value >> 32U) & 0xffffffffULL);
            low = static_cast<DWORD>(value & 0xffffffffULL);
        }

        /// CreateOrOpen gives up after losing the race between its open and its create this many times.
        constexpr int MaxCreateOrOpenAttempts = 3;

        /// What CreateNew reports for a name that an existing section holds.
        [[noreturn]] void throwSectionExists()
        {
            throw Error{"shared memory object already exists", ErrorKind::AlreadyExists,
                        static_cast<int>(ERROR_ALREADY_EXISTS)};
        }

        /// Whether a section named `sectionName` exists. An open asks only for SectionAccess, and a section whose DACL
        /// refuses even that still answers ERROR_ACCESS_DENIED rather than ERROR_FILE_NOT_FOUND.
        bool sectionExists(const char* const sectionName) noexcept
        {
            HANDLE const existing = ::OpenFileMappingA(native::SectionAccess, FALSE, sectionName);
            if (existing != nullptr)
            {
                static_cast<void>(::CloseHandle(existing));
                return true;
            }
            return ::GetLastError() == ERROR_ACCESS_DENIED;
        }

        /// Opens or creates a pagefile-backed section, committed in full at creation. Opening asks only for
        /// SectionAccess, so a peer whose DACL grants nothing more can open the section.
        HANDLE openMapping(const char* const sectionName, const ObjectNamespace objectNamespace, const std::size_t size,
                           const SharedMemoryOpenMode mode, SECURITY_ATTRIBUTES* const security, bool& created)
        {
            created = false;
            if (mode == SharedMemoryOpenMode::OpenExisting)
            {
                HANDLE const mapping = ::OpenFileMappingA(native::SectionAccess, FALSE, sectionName);
                if (mapping == nullptr)
                {
                    throwSystemError("OpenFileMappingA");
                }
                return mapping;
            }

            DWORD high = 0U;
            DWORD low = 0U;
            splitSize(size, high, low);
            for (int attempt = 1;; ++attempt)
            {
                if (mode == SharedMemoryOpenMode::CreateOrOpen)
                {
                    // CreateFileMappingA asks for full access to an existing section, so open first.
                    HANDLE const existing = ::OpenFileMappingA(native::SectionAccess, FALSE, sectionName);
                    if (existing != nullptr)
                    {
                        return existing;
                    }
                    if (::GetLastError() != ERROR_FILE_NOT_FOUND)
                    {
                        throwSystemError("OpenFileMappingA");
                    }
                }
                HANDLE const mapping =
                    ::CreateFileMappingA(INVALID_HANDLE_VALUE, security, PAGE_READWRITE, high, low, sectionName);
                if (mapping == nullptr)
                {
                    const DWORD error = ::GetLastError();
                    // CreateFileMappingA asks for full access to an existing section, so it also fails with
                    // ERROR_ACCESS_DENIED when a section holds the name and its DACL refuses that access.
                    if (error == ERROR_ACCESS_DENIED)
                    {
                        // Another process created the section after the open above: open it again.
                        if ((mode == SharedMemoryOpenMode::CreateOrOpen) && (attempt < MaxCreateOrOpenAttempts))
                        {
                            continue;
                        }
                        // Report the taken name as for any existing section, not as a namespace this process may
                        // not create objects in.
                        if ((mode == SharedMemoryOpenMode::CreateNew) && sectionExists(sectionName))
                        {
                            throwSectionExists();
                        }
                        // Outside session 0, Windows refuses this without the privilege.
                        if (objectNamespace == ObjectNamespace::Global)
                        {
                            throw Error{"CreateFileMappingA failed with error 5: creating a Global\\ section needs "
                                        "SeCreateGlobalPrivilege",
                                        ErrorKind::AccessDenied, static_cast<int>(error)};
                        }
                    }
                    ::SetLastError(error);
                    throwSystemError("CreateFileMappingA");
                }
                const DWORD lastError = ::GetLastError();
                if ((mode == SharedMemoryOpenMode::CreateNew) && (lastError == ERROR_ALREADY_EXISTS))
                {
                    static_cast<void>(::CloseHandle(mapping));
                    throwSectionExists();
                }
                created = lastError != ERROR_ALREADY_EXISTS;
                return mapping;
            }
        }

        /// Maps the whole section and returns the view size, which Windows rounds up to whole pages.
        void* mapWholeSection(HANDLE const mapping, std::size_t& mappedSize)
        {
            void* const data = ::MapViewOfFile(mapping, native::SectionAccess, 0U, 0U, 0U);
            if (data == nullptr)
            {
                throwSystemError("MapViewOfFile");
            }
            MEMORY_BASIC_INFORMATION information{};
            if (::VirtualQuery(data, &information, sizeof(information)) == 0U)
            {
                static_cast<void>(::UnmapViewOfFile(data));
                throwSystemError("VirtualQuery view");
            }
            mappedSize = information.RegionSize;
            return data;
        }

        /// Maps `size` bytes of a section anywhere, or over the placeholder range [requestedAddress,
        /// requestedAddress + size) of a VirtualAddressWindow.
        void* mapMapping(HANDLE const mapping, const std::size_t size, void* const requestedAddress)
        {
            if (requestedAddress == nullptr)
            {
                void* const data = ::MapViewOfFile(mapping, native::SectionAccess, 0U, 0U, size);
                if (data == nullptr)
                {
                    throwSystemError("MapViewOfFile");
                }
                return data;
            }
            if (!placeholdersAvailable())
            {
                throw Error{"Windows placeholder mappings are unavailable", ErrorKind::Unsupported};
            }
            void* data = nullptr;
            const DWORD error = mapPlaceholderView(mapping, requestedAddress, size, data);
            if (error != ERROR_SUCCESS)
            {
                // A section smaller than the view refuses it with ERROR_ACCESS_DENIED too.
                std::size_t sectionBytes = size;
                if (error == ERROR_ACCESS_DENIED)
                {
                    static_cast<void>(::UnmapViewOfFile(mapWholeSection(mapping, sectionBytes)));
                }
                if (sectionBytes < size)
                {
                    throw Error{"shared memory object is smaller than expected", ErrorKind::SizeMismatch};
                }
                throwSystemError("MapViewOfFile3", static_cast<int>(error),
                                 classifySystemError(static_cast<int>(error)));
            }
            return data;
        }
    } // namespace

    SharedMemory makePlatformSharedMemory(const char* const name, const std::size_t size, void* const requestedAddress,
                                          const SharedMemoryOpenMode mode, const SharedMemoryOptions& options,
                                          const detail::InitializeObject initialize, void* const context)
    {
        validateSharedMemoryArguments(name, size,
                                      (mode != SharedMemoryOpenMode::OpenExisting) || (requestedAddress != nullptr));
        const std::string sectionName = native::sectionObjectName(options.access.objectNamespace, name);
        native::SecurityAttributes security{options.access.windowsSecurityDescriptor};
        bool created = false;
        HANDLE const mapping =
            openMapping(sectionName.c_str(), options.access.objectNamespace, size, mode, security.get(), created);
        void* data = nullptr;
        std::size_t mappedSize = size;
        try
        {
            if ((!created) && (requestedAddress == nullptr))
            {
                data = mapWholeSection(mapping, mappedSize);
                if (mappedSize < size)
                {
                    throw Error{"shared memory object is smaller than expected", ErrorKind::SizeMismatch};
                }
            }
            else
            {
                data = mapMapping(mapping, size, requestedAddress);
            }
            // The section is visible from its creation on, so openers may already see it while it is initialized.
            if (created && (initialize != nullptr))
            {
                initialize(data, size, context);
            }
        }
        catch (...)
        {
            if (data != nullptr)
            {
                unmapView(data, requestedAddress != nullptr);
            }
            // A created section and its name disappear with this handle unless another process opened it meanwhile.
            static_cast<void>(::CloseHandle(mapping));
            throw;
        }
        SharedMemory memory{};
        SharedMemoryAccess::initialize(memory, name, options.access.objectNamespace, mappedSize, -1, mapping, data,
                                       requestedAddress != nullptr, created);
        return memory;
    }

    bool platformAtomicPublicationAvailable() noexcept
    {
        return false;
    }

    void platformSetPublicationModeForTest(const detail::PublicationMode mode) noexcept
    {
        static_cast<void>(mode);
    }

    void SharedMemory::close() noexcept
    {
        if (data_ != nullptr)
        {
            unmapView(data_, placeholderView_);
            data_ = nullptr;
        }
        if (mappingHandle_ != nullptr)
        {
            static_cast<void>(::CloseHandle(static_cast<HANDLE>(mappingHandle_)));
            mappingHandle_ = nullptr;
        }
        placeholderView_ = false;
        size_ = 0U;
        unlinkOnClose_ = false;
    }

    void SharedMemory::unlinkName() noexcept
    {
        unlinkOnClose_ = false;
    }

    RawSharedMemoryMapping SharedMemory::release() noexcept
    {
        const RawSharedMemoryMapping mapping{data_, size_, mappingHandle_, 0, placeholderView_};
        SharedMemoryAccess::resetMovedFrom(*this);
        return mapping;
    }

    RawSharedMemoryMapping mapSharedMemoryAtNoThrow(const char* const name, const ObjectNamespace objectNamespace,
                                                    const std::size_t size, void* const requestedAddress) noexcept
    {
        RawSharedMemoryMapping mapping{nullptr, 0U, nullptr, 0, false};
        if ((size == 0U) || (requestedAddress == nullptr) || (!isValidSharedObjectName(name)))
        {
            mapping.error = static_cast<int>(ERROR_INVALID_PARAMETER);
            return mapping;
        }
        mpcabi::detail::StaticString<sizeof("Global\\") + MaxSharedObjectNameBytes> sectionName{};
        sectionName.append(native::namespacePrefix(objectNamespace));
        sectionName.append(name);
        if (sectionName.truncated())
        {
            mapping.error = static_cast<int>(ERROR_INVALID_NAME);
            return mapping;
        }
        HANDLE const section = ::OpenFileMappingA(native::SectionAccess, FALSE, sectionName.c_str());
        if (section == nullptr)
        {
            mapping.error = static_cast<int>(::GetLastError());
            return mapping;
        }
        void* view = nullptr;
        const DWORD error = mapPlaceholderView(section, requestedAddress, size, view);
        if (error != ERROR_SUCCESS)
        {
            static_cast<void>(::CloseHandle(section));
            mapping.error = static_cast<int>(error);
            return mapping;
        }
        mapping.data = view;
        mapping.size = size;
        mapping.mappingHandle = section;
        mapping.reservedView = true;
        return mapping;
    }

    void unmapViewNoThrow(RawSharedMemoryMapping& mapping, const RangeAfterUnmap after) noexcept
    {
        // Windows has no inaccessible reservation besides the placeholder, so both choices leave one.
        static_cast<void>(after);
        if (mapping.data != nullptr)
        {
            unmapView(mapping.data, mapping.reservedView);
        }
        mapping.data = nullptr;
        mapping.size = 0U;
        mapping.error = 0;
        mapping.reservedView = false;
    }

    void unmapSharedMemoryNoThrow(RawSharedMemoryMapping& mapping, const RangeAfterUnmap after) noexcept
    {
        unmapViewNoThrow(mapping, after);
        if (mapping.mappingHandle != nullptr)
        {
            static_cast<void>(::CloseHandle(static_cast<HANDLE>(mapping.mappingHandle)));
            mapping.mappingHandle = nullptr;
        }
    }

    bool unlinkSharedMemory(const char* const name) noexcept
    {
        // A section name disappears with the last handle to the section; there is nothing to remove.
        static_cast<void>(name);
        return true;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
