// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "shared_memory_platform.hpp"

#include <mpcabi/os/error.hpp>
#include <string>
#include <utility>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    void validateSharedMemoryArguments(const char* const name, const std::size_t size, const bool sizeRequired)
    {
        if (!isValidSharedObjectName(name))
        {
            throw Error{"invalid shared memory name", ErrorKind::InvalidName};
        }
        if (sizeRequired && (size == 0U))
        {
            throw Error{"shared memory size must be non-zero", ErrorKind::InvalidArgument};
        }
    }

    void SharedMemoryAccess::initialize(SharedMemory& memory, const char* const name,
                                        const ObjectNamespace objectNamespace, const std::size_t size,
                                        const std::intptr_t descriptor, void* const mappingHandle, void* const data,
                                        const bool placeholderView, const bool unlinkOnClose) noexcept
    {
        memory.name_.fill('\0');
        // `name` passed isValidSharedObjectName, so it fits with its terminator.
        for (std::size_t index = 0U; (name[index] != '\0') && ((index + 1U) < memory.name_.size()); ++index)
        {
            memory.name_[index] = name[index];
        }
        memory.data_ = data;
        memory.size_ = size;
        memory.descriptor_ = descriptor;
        memory.mappingHandle_ = mappingHandle;
        memory.objectNamespace_ = objectNamespace;
        memory.placeholderView_ = placeholderView;
        memory.unlinkOnClose_ = unlinkOnClose;
    }

    void SharedMemoryAccess::resetMovedFrom(SharedMemory& memory) noexcept
    {
        memory.name_.fill('\0');
        memory.data_ = nullptr;
        memory.size_ = 0U;
        memory.descriptor_ = -1;
        memory.mappingHandle_ = nullptr;
        memory.objectNamespace_ = ObjectNamespace::Local;
        memory.placeholderView_ = false;
        memory.unlinkOnClose_ = false;
    }

    SharedMemory::SharedMemory() noexcept
        : name_{}, data_{nullptr}, size_{0U}, descriptor_{-1}, mappingHandle_{nullptr},
          objectNamespace_{ObjectNamespace::Local}, placeholderView_{false}, unlinkOnClose_{false}
    {
    }

    SharedMemory::~SharedMemory()
    {
        close();
    }

    SharedMemory::SharedMemory(SharedMemory&& other) noexcept
        : name_{other.name_}, data_{other.data_}, size_{other.size_}, descriptor_{other.descriptor_},
          mappingHandle_{other.mappingHandle_}, objectNamespace_{other.objectNamespace_},
          placeholderView_{other.placeholderView_}, unlinkOnClose_{other.unlinkOnClose_}
    {
        SharedMemoryAccess::resetMovedFrom(other);
    }

    SharedMemory& SharedMemory::operator=(SharedMemory&& other) noexcept
    {
        if (this != &other)
        {
            close();
            name_ = other.name_;
            data_ = other.data_;
            size_ = other.size_;
            descriptor_ = other.descriptor_;
            mappingHandle_ = other.mappingHandle_;
            objectNamespace_ = other.objectNamespace_;
            placeholderView_ = other.placeholderView_;
            unlinkOnClose_ = other.unlinkOnClose_;
            SharedMemoryAccess::resetMovedFrom(other);
        }
        return *this;
    }

    SharedMemory SharedMemory::createNew(const std::string_view name, const std::size_t size,
                                         const SharedMemoryOptions& options)
    {
        const std::string ownedName{name};
        return createNew(ownedName.c_str(), size, options);
    }

    SharedMemory SharedMemory::createNew(const char* const name, const std::size_t size,
                                         const SharedMemoryOptions& options)
    {
        return makePlatformSharedMemory(name, size, nullptr, SharedMemoryOpenMode::CreateNew, options);
    }

    SharedMemory SharedMemory::openExisting(const std::string_view name, const SharedMemoryOptions& options)
    {
        const std::string ownedName{name};
        return openExisting(ownedName.c_str(), options);
    }

    SharedMemory SharedMemory::openExisting(const char* const name, const SharedMemoryOptions& options)
    {
        return makePlatformSharedMemory(name, 0U, nullptr, SharedMemoryOpenMode::OpenExisting, options);
    }

    SharedMemory SharedMemory::openExisting(const std::string_view name, const std::size_t minimumSize,
                                            const SharedMemoryOptions& options)
    {
        const std::string ownedName{name};
        return openExisting(ownedName.c_str(), minimumSize, options);
    }

    SharedMemory SharedMemory::openExisting(const char* const name, const std::size_t minimumSize,
                                            const SharedMemoryOptions& options)
    {
        return makePlatformSharedMemory(name, minimumSize, nullptr, SharedMemoryOpenMode::OpenExisting, options);
    }

    SharedMemory SharedMemory::createOrOpen(const std::string_view name, const std::size_t size,
                                            const SharedMemoryOptions& options)
    {
        const std::string ownedName{name};
        return createOrOpen(ownedName.c_str(), size, options);
    }

    SharedMemory SharedMemory::createOrOpen(const char* const name, const std::size_t size,
                                            const SharedMemoryOptions& options)
    {
        return makePlatformSharedMemory(name, size, nullptr, SharedMemoryOpenMode::CreateOrOpen, options);
    }

    SharedMemory SharedMemory::createNewAt(const std::string_view name, const std::size_t size,
                                           void* const requestedAddress, const SharedMemoryOptions& options)
    {
        const std::string ownedName{name};
        return createNewAt(ownedName.c_str(), size, requestedAddress, options);
    }

    SharedMemory SharedMemory::createNewAt(const char* const name, const std::size_t size, void* const requestedAddress,
                                           const SharedMemoryOptions& options)
    {
        return makePlatformSharedMemory(name, size, requestedAddress, SharedMemoryOpenMode::CreateNew, options);
    }

    SharedMemory SharedMemory::openExistingAt(const std::string_view name, const std::size_t size,
                                              void* const requestedAddress, const SharedMemoryOptions& options)
    {
        const std::string ownedName{name};
        return openExistingAt(ownedName.c_str(), size, requestedAddress, options);
    }

    SharedMemory SharedMemory::openExistingAt(const char* const name, const std::size_t size,
                                              void* const requestedAddress, const SharedMemoryOptions& options)
    {
        return makePlatformSharedMemory(name, size, requestedAddress, SharedMemoryOpenMode::OpenExisting, options);
    }

    void* SharedMemory::data() noexcept
    {
        return data_;
    }

    const void* SharedMemory::data() const noexcept
    {
        return data_;
    }

    std::size_t SharedMemory::size() const noexcept
    {
        return size_;
    }

    bool SharedMemory::valid() const noexcept
    {
        return data_ != nullptr;
    }

    bool SharedMemory::ownsName() const noexcept
    {
        return unlinkOnClose_;
    }

    const char* SharedMemory::name() const noexcept
    {
        return name_.data();
    }

    ObjectNamespace SharedMemory::objectNamespace() const noexcept
    {
        return objectNamespace_;
    }

    std::intptr_t SharedMemory::nativeDescriptor() const noexcept
    {
        return descriptor_;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os

namespace mpcabi::os::detail
{
    MPCABI_BEGIN_NAMESPACE

    SharedMemory createInitialized(const char* const name, const std::size_t size, void* const requestedAddress,
                                   const SharedMemoryOptions& options, const InitializeObject initialize,
                                   void* const context)
    {
        return makePlatformSharedMemory(name, size, requestedAddress, SharedMemoryOpenMode::CreateNew, options,
                                        initialize, context);
    }

    bool atomicPublicationAvailable() noexcept
    {
        return platformAtomicPublicationAvailable();
    }

    void setPublicationModeForTest(const PublicationMode mode) noexcept
    {
        platformSetPublicationModeForTest(mode);
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os::detail
