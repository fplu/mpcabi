// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Creating shared-memory objects that other processes see only once they are complete. Used by mpcabi; not part of
/// the API.

#pragma once

#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/os/shared_memory.hpp>

namespace mpcabi::os::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Fills a new object; `size` is the size passed to createInitialized.
    using InitializeObject = void (*)(void* data, std::size_t size, void* context);

    /// SharedMemory::createNew, or createNewAt for a non-null `requestedAddress`, that runs `initialize` on the new
    /// mapping before other processes can open the object. On Linux with atomic publication (see
    /// atomicPublicationAvailable) the name appears only after `initialize` returned. Otherwise the name exists
    /// during `initialize`: a Windows section is visible from its creation on. If `initialize` throws, the object is
    /// discarded, a fixed range goes back to its window, and the exception propagates. A taken name throws os::Error
    /// with ErrorKind::AlreadyExists before `initialize` runs; with atomic publication also after it ran, when another
    /// process took the name meanwhile.
    MPCABI_API SharedMemory createInitialized(const char* name, std::size_t size, void* requestedAddress,
                                              const SharedMemoryOptions& options, InitializeObject initialize,
                                              void* context);

    /// True when POSIX objects are published only once complete: /dev/shm supports O_TMPFILE and /proc names open
    /// descriptors, so a new object is built unnamed and linked into /dev/shm with its final mode, size and contents.
    /// Otherwise an opener can find a new object before its mode, size and contents are final. Always false on
    /// Windows.
    MPCABI_API bool atomicPublicationAvailable() noexcept;

    /// Publication of new POSIX objects.
    enum class PublicationMode : std::uint8_t
    {
        /// Atomic when atomicPublicationAvailable(), the named shm_open path otherwise.
        Automatic,

        /// Always the named path, as on a system without O_TMPFILE or /proc.
        NonAtomic
    };

    /// Tests only: forces the named creation path in this process, or returns to automatic selection. Not
    /// synchronized with creations running on other threads. Does nothing on Windows.
    MPCABI_API void setPublicationModeForTest(PublicationMode mode) noexcept;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os::detail
