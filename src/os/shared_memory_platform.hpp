// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/os/detail/publication.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_memory.hpp>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    /// Selects how a shared-memory object is opened by the platform backend.
    enum class SharedMemoryOpenMode
    {
        CreateNew,
        OpenExisting,
        CreateOrOpen
    };

    /// Creates one shared-memory wrapper using the current platform backend. `size` is the creation size, the
    /// minimum size of an existing object (0: any), or the exact view size when `requestedAddress` is set.
    /// `initialize` (CreateNew only) fills the new object before other processes may open it.
    SharedMemory makePlatformSharedMemory(const char* name, std::size_t size, void* requestedAddress,
                                          SharedMemoryOpenMode mode, const SharedMemoryOptions& options,
                                          detail::InitializeObject initialize = nullptr, void* context = nullptr);

    /// Platform part of detail::atomicPublicationAvailable.
    bool platformAtomicPublicationAvailable() noexcept;

    /// Platform part of detail::setPublicationModeForTest.
    void platformSetPublicationModeForTest(detail::PublicationMode mode) noexcept;

    /// Throws os::Error unless `name` is a valid shared object name and, when required, `size` is non-zero.
    void validateSharedMemoryArguments(const char* name, std::size_t size, bool sizeRequired);

    /// Grants implementation helpers controlled access to SharedMemory internals.
    struct SharedMemoryAccess final
    {
        /// `name` must already be a valid shared object name.
        static void initialize(SharedMemory& memory, const char* name, ObjectNamespace objectNamespace,
                               std::size_t size, std::intptr_t descriptor, void* mappingHandle, void* data,
                               bool placeholderView, bool unlinkOnClose) noexcept;
        static void resetMovedFrom(SharedMemory& memory) noexcept;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
