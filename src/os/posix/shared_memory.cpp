// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements POSIX shared_memory.cpp.

#include "../shared_memory_platform.hpp"

#include <cerrno>
#include <fcntl.h>
#include <mpcabi/detail/static_string.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mpcabi::os
{
    namespace
    {
        /// Converts an endpoint name to a POSIX shared-memory object name without allocation.
        mpcabi::detail::StaticString<192U> normalizeName(const char* const name) noexcept
        {
            mpcabi::detail::StaticString<192U> normalized{};
            normalized.appendChar('/');
            if (name == nullptr)
            {
                return normalized;
            }
            std::size_t index = 0U;
            while (name[index] != '\0')
            {
                const char character = name[index];
                if ((character == '/') || (character == '\\') || (character == ':'))
                {
                    normalized.appendChar('_');
                }
                else
                {
                    normalized.appendChar(character);
                }
                ++index;
            }
            return normalized;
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

        /// Opens a POSIX shared-memory file descriptor and validates the object size.
        int openDescriptor(const char* const name, const std::size_t size, const SharedMemoryOpenMode mode,
                           bool& created)
        {
            created = false;
            const auto normalizedName = normalizeName(name);
            int fileDescriptor = -1;
            if (mode == SharedMemoryOpenMode::CreateNew)
            {
                fileDescriptor =
                    ::shm_open(normalizedName.c_str(), O_RDWR | O_CREAT | O_EXCL, static_cast<mode_t>(0600));
                if (fileDescriptor < 0)
                {
                    throwSystemError("shm_open create");
                }
                created = true;
            }
            else if (mode == SharedMemoryOpenMode::OpenExisting)
            {
                fileDescriptor = ::shm_open(normalizedName.c_str(), O_RDWR, static_cast<mode_t>(0600));
                if (fileDescriptor < 0)
                {
                    throwSystemError("shm_open open");
                }
            }
            else
            {
                fileDescriptor =
                    ::shm_open(normalizedName.c_str(), O_RDWR | O_CREAT | O_EXCL, static_cast<mode_t>(0600));
                if (fileDescriptor >= 0)
                {
                    created = true;
                }
                else if (errno == EEXIST)
                {
                    fileDescriptor = ::shm_open(normalizedName.c_str(), O_RDWR, static_cast<mode_t>(0600));
                    if (fileDescriptor < 0)
                    {
                        throwSystemError("shm_open open existing");
                    }
                }
                else
                {
                    throwSystemError("shm_open create or open");
                }
            }

            if (created)
            {
                if (::ftruncate(fileDescriptor, static_cast<off_t>(size)) != 0)
                {
                    const int savedErrno = errno;
                    static_cast<void>(::close(fileDescriptor));
                    static_cast<void>(::shm_unlink(normalizedName.c_str()));
                    errno = savedErrno;
                    throwSystemError("ftruncate");
                }
                return fileDescriptor;
            }

            struct stat status
            {
            };
            if (::fstat(fileDescriptor, &status) != 0)
            {
                const int savedErrno = errno;
                static_cast<void>(::close(fileDescriptor));
                errno = savedErrno;
                throwSystemError("fstat shared memory");
            }
            if (static_cast<std::size_t>(status.st_size) != size)
            {
                static_cast<void>(::close(fileDescriptor));
                throw Error{"shared memory size mismatch"};
            }
            return fileDescriptor;
        }

        /// Maps a POSIX shared-memory file descriptor at any address or replaces one caller-owned reserved window.
        ///
        /// Fixed-address callers reserve the virtual range first, then intentionally replace that placeholder with the
        /// shared mapping. MAP_FIXED is therefore the required semantic here rather than a best-effort placement hint.
        void* mapDescriptor(const int fileDescriptor, const std::size_t size, void* const requestedAddress)
        {
            if (requestedAddress == nullptr)
            {
                void* const data = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fileDescriptor, 0);
                if (data == MAP_FAILED)
                {
                    throwSystemError("mmap");
                }
                return data;
            }

            void* const data =
                ::mmap(requestedAddress, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fileDescriptor, 0);
            if (data == MAP_FAILED)
            {
                throwSystemError("mmap fixed replace");
            }
            return data;
        }
    } // namespace

    std::intptr_t invalidSharedMemoryNativeHandle() noexcept
    {
        return -1;
    }

    /// Creates one SharedMemory object from an already-open descriptor.
    SharedMemory makePlatformSharedMemory(const char* const name, const std::size_t size, void* const requestedAddress,
                                          const SharedMemoryOpenMode mode)
    {
        validateOpenArguments(name, size);
        SharedMemory memory{};
        const auto normalizedName = normalizeName(name);
        bool created = false;
        const int fileDescriptor = openDescriptor(name, size, mode, created);
        void* data = nullptr;
        try
        {
            data = mapDescriptor(fileDescriptor, size, requestedAddress);
        }
        catch (...)
        {
            static_cast<void>(::close(fileDescriptor));
            if (created)
            {
                static_cast<void>(::shm_unlink(normalizedName.c_str()));
            }
            throw;
        }
        SharedMemoryAccess::initialize(memory, normalizedName.c_str(), size,
                                       static_cast<std::intptr_t>(fileDescriptor), nullptr, data, created);
        return memory;
    }

    /// \brief Implements close.
    void SharedMemory::close() noexcept
    {
        if (data_ != nullptr)
        {
            static_cast<void>(::munmap(data_, size_));
            data_ = nullptr;
        }
        if (nativeHandle_ >= 0)
        {
            static_cast<void>(::close(static_cast<int>(nativeHandle_)));
            nativeHandle_ = -1;
        }
        if (unlinkOnClose_ && (name_[0] != '\0'))
        {
            static_cast<void>(::shm_unlink(name_.data()));
            unlinkOnClose_ = false;
        }
        size_ = 0U;
        mappingHandle_ = nullptr;
    }

    /// \brief Implements mapSharedMemoryAtNoThrow.
    RawSharedMemoryMapping mapSharedMemoryAtNoThrow(const char* const name, const std::size_t size,
                                                    void* const requestedAddress) noexcept
    {
        RawSharedMemoryMapping mapping{nullptr, 0U, -1, nullptr};
        if ((name == nullptr) || (size == 0U) || (requestedAddress == nullptr) || (!isValidObjectName(name)))
        {
            return mapping;
        }
        bool created = false;
        int fileDescriptor = -1;
        try
        {
            fileDescriptor = openDescriptor(name, size, SharedMemoryOpenMode::OpenExisting, created);
            void* const data = mapDescriptor(fileDescriptor, size, requestedAddress);
            mapping.data = data;
            mapping.size = size;
            mapping.nativeHandle = static_cast<std::intptr_t>(fileDescriptor);
            mapping.mappingHandle = nullptr;
            return mapping;
        }
        catch (...)
        {
            if (fileDescriptor >= 0)
            {
                static_cast<void>(::close(fileDescriptor));
            }
            return mapping;
        }
    }

    /// \brief Implements unmapSharedMemoryNoThrow.
    void unmapSharedMemoryNoThrow(RawSharedMemoryMapping& mapping) noexcept
    {
        const bool hasMapping = mapping.size != 0U;
        if (mapping.data != nullptr)
        {
            static_cast<void>(::munmap(mapping.data, mapping.size));
            mapping.data = nullptr;
        }
        if (hasMapping && (mapping.nativeHandle >= 0))
        {
            static_cast<void>(::close(static_cast<int>(mapping.nativeHandle)));
            mapping.nativeHandle = -1;
        }
        mapping.size = 0U;
        mapping.mappingHandle = nullptr;
    }

} // namespace mpcabi::os
