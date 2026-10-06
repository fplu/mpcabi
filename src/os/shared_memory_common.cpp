// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements platform-independent SharedMemory members.

#include "shared_memory_platform.hpp"

#include <string>
#include <utility>

namespace mpcabi::os
{

    void SharedMemoryAccess::initialize(SharedMemory& memory, const char* const name, const std::size_t size,
                                        const std::intptr_t nativeHandle, void* const mappingHandle, void* const data,
                                        const bool unlinkOnClose) noexcept
    {
        memory.name_.fill('\0');
        if (name != nullptr)
        {
            std::size_t index = 0U;
            while ((name[index] != '\0') && (index + 1U < memory.name_.size()))
            {
                memory.name_[index] = name[index];
                ++index;
            }
        }
        memory.data_ = data;
        memory.size_ = size;
        memory.nativeHandle_ = nativeHandle;
        memory.mappingHandle_ = mappingHandle;
        memory.unlinkOnClose_ = unlinkOnClose;
    }

    void SharedMemoryAccess::resetMovedFrom(SharedMemory& memory) noexcept
    {
        memory.name_.fill('\0');
        memory.data_ = nullptr;
        memory.size_ = 0U;
        memory.nativeHandle_ = invalidSharedMemoryNativeHandle();
        memory.mappingHandle_ = nullptr;
        memory.unlinkOnClose_ = false;
    }

    /// \brief Implements SharedMemory::SharedMemory.
    SharedMemory::SharedMemory() noexcept
        : name_{}, data_{nullptr}, size_{0U}, nativeHandle_{invalidSharedMemoryNativeHandle()},
          mappingHandle_{nullptr}, unlinkOnClose_{false}
    {
    }

    /// \brief Implements SharedMemory::SharedMemory.
    SharedMemory::~SharedMemory()
    {
        close();
    }

    /// \brief Implements SharedMemory::SharedMemory.
    SharedMemory::SharedMemory(SharedMemory&& other) noexcept
        : name_{other.name_}, data_{other.data_}, size_{other.size_}, nativeHandle_{other.nativeHandle_},
          mappingHandle_{other.mappingHandle_}, unlinkOnClose_{other.unlinkOnClose_}
    {
        SharedMemoryAccess::resetMovedFrom(other);
    }

    /// \brief Implements SharedMemory assignment operator.
    SharedMemory& SharedMemory::operator=(SharedMemory&& other) noexcept
    {
        if (this != &other)
        {
            close();
            name_ = other.name_;
            data_ = other.data_;
            size_ = other.size_;
            nativeHandle_ = other.nativeHandle_;
            mappingHandle_ = other.mappingHandle_;
            unlinkOnClose_ = other.unlinkOnClose_;
            SharedMemoryAccess::resetMovedFrom(other);
        }
        return *this;
    }

    /// \brief Implements createNew.
    SharedMemory SharedMemory::createNew(const std::string_view name, const std::size_t size)
    {
        const std::string ownedName{name};
        return createNew(ownedName.c_str(), size);
    }

    /// \brief Implements createNew.
    SharedMemory SharedMemory::createNew(const char* const name, const std::size_t size)
    {
        return makePlatformSharedMemory(name, size, nullptr, SharedMemoryOpenMode::CreateNew);
    }

    /// \brief Implements openExisting.
    SharedMemory SharedMemory::openExisting(const std::string_view name, const std::size_t size)
    {
        const std::string ownedName{name};
        return openExisting(ownedName.c_str(), size);
    }

    /// \brief Implements openExisting.
    SharedMemory SharedMemory::openExisting(const char* const name, const std::size_t size)
    {
        return makePlatformSharedMemory(name, size, nullptr, SharedMemoryOpenMode::OpenExisting);
    }

    /// \brief Implements createOrOpen.
    SharedMemory SharedMemory::createOrOpen(const std::string_view name, const std::size_t size)
    {
        const std::string ownedName{name};
        return createOrOpen(ownedName.c_str(), size);
    }

    /// \brief Implements createOrOpen.
    SharedMemory SharedMemory::createOrOpen(const char* const name, const std::size_t size)
    {
        return makePlatformSharedMemory(name, size, nullptr, SharedMemoryOpenMode::CreateOrOpen);
    }

    /// \brief Implements createNewAt.
    SharedMemory SharedMemory::createNewAt(const std::string_view name, const std::size_t size,
                                           void* const requestedAddress)
    {
        const std::string ownedName{name};
        return createNewAt(ownedName.c_str(), size, requestedAddress);
    }

    /// \brief Implements createNewAt.
    SharedMemory SharedMemory::createNewAt(const char* const name, const std::size_t size, void* const requestedAddress)
    {
        return makePlatformSharedMemory(name, size, requestedAddress, SharedMemoryOpenMode::CreateNew);
    }

    /// \brief Implements openExistingAt.
    SharedMemory SharedMemory::openExistingAt(const std::string_view name, const std::size_t size,
                                              void* const requestedAddress)
    {
        const std::string ownedName{name};
        return openExistingAt(ownedName.c_str(), size, requestedAddress);
    }

    /// \brief Implements openExistingAt.
    SharedMemory SharedMemory::openExistingAt(const char* const name, const std::size_t size,
                                              void* const requestedAddress)
    {
        return makePlatformSharedMemory(name, size, requestedAddress, SharedMemoryOpenMode::OpenExisting);
    }

    /// \brief Implements createOrOpenAt.
    SharedMemory SharedMemory::createOrOpenAt(const std::string_view name, const std::size_t size,
                                              void* const requestedAddress)
    {
        const std::string ownedName{name};
        return createOrOpenAt(ownedName.c_str(), size, requestedAddress);
    }

    /// \brief Implements createOrOpenAt.
    SharedMemory SharedMemory::createOrOpenAt(const char* const name, const std::size_t size,
                                              void* const requestedAddress)
    {
        return makePlatformSharedMemory(name, size, requestedAddress, SharedMemoryOpenMode::CreateOrOpen);
    }

    /// \brief Implements data.
    void* SharedMemory::data() noexcept
    {
        return data_;
    }

    /// \brief Implements data.
    const void* SharedMemory::data() const noexcept
    {
        return data_;
    }

    /// \brief Implements size.
    std::size_t SharedMemory::size() const noexcept
    {
        return size_;
    }

    /// \brief Implements valid.
    bool SharedMemory::valid() const noexcept
    {
        return data_ != nullptr;
    }

    /// \brief Implements ownsName.
    bool SharedMemory::ownsName() const noexcept
    {
        return unlinkOnClose_;
    }

} // namespace mpcabi::os
