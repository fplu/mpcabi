// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <cstdint>
#include <mpcabi/os/shared_memory.hpp>

namespace mpcabi::os
{

    /// Selects how a shared-memory object is opened by the platform backend.
    enum class SharedMemoryOpenMode
    {
        CreateNew,
        OpenExisting,
        CreateOrOpen
    };

    /// Returns the native-handle sentinel used by the current platform backend.
    std::intptr_t invalidSharedMemoryNativeHandle() noexcept;

    /// Creates one shared-memory wrapper using the current platform backend.
    SharedMemory makePlatformSharedMemory(const char* name, std::size_t size, void* requestedAddress,
                                          SharedMemoryOpenMode mode);

    /// Grants implementation helpers controlled access to SharedMemory internals.
    struct SharedMemoryAccess final
    {
        static void initialize(SharedMemory& memory, const char* name, std::size_t size, std::intptr_t nativeHandle,
                               void* mappingHandle, void* data, bool unlinkOnClose) noexcept;
        static void resetMovedFrom(SharedMemory& memory) noexcept;
    };

} // namespace mpcabi::os
