// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Advanced support API used by mpcabi.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace mpcabi::os
{

    /// Stores a raw shared-memory mapping returned by no-throw low-level helpers.
    struct RawSharedMemoryMapping final
    {
        /// Mapped memory address, or null when mapping failed.
        void* data;

        /// Mapped byte size.
        std::size_t size;

        /// Native file descriptor or invalid platform value.
        std::intptr_t nativeHandle;

        /// Native mapping object handle used by Windows.
        void* mappingHandle;
    };

    /// Opens and maps a shared-memory object at an exact address without throwing.
    RawSharedMemoryMapping mapSharedMemoryAtNoThrow(const char* name, std::size_t size,
                                                    void* requestedAddress) noexcept;

    /// Releases a raw no-throw shared-memory mapping.
    void unmapSharedMemoryNoThrow(RawSharedMemoryMapping& mapping) noexcept;

    /// Owns one named shared-memory mapping.
    class SharedMemory final
    {
      public:
        /// Creates an invalid shared-memory object.
        SharedMemory() noexcept;

        /// Releases the mapping and native handle.
        ~SharedMemory();

        SharedMemory(const SharedMemory&) = delete;
        SharedMemory& operator=(const SharedMemory&) = delete;

        /// Moves a shared-memory object.
        SharedMemory(SharedMemory&& other) noexcept;

        /// Move-assigns a shared-memory object.
        SharedMemory& operator=(SharedMemory&& other) noexcept;

        /// Creates a new mapping and unlinks/removes it when this owner is destroyed.
        static SharedMemory createNew(const char* name, std::size_t size);

        /// Creates a new mapping and unlinks/removes it when this owner is destroyed.
        static SharedMemory createNew(std::string_view name, std::size_t size);

        /// Opens an existing mapping and validates that it can expose the requested byte size.
        static SharedMemory openExisting(const char* name, std::size_t size);

        /// Opens an existing mapping and validates that it can expose the requested byte size.
        static SharedMemory openExisting(std::string_view name, std::size_t size);

        /// Creates or opens a mapping with at least the requested size.
        /// The process that creates the object owns the name and unlinks/removes it on destruction.
        static SharedMemory createOrOpen(const char* name, std::size_t size);

        /// Creates or opens a mapping with at least the requested size.
        /// The process that creates the object owns the name and unlinks/removes it on destruction.
        static SharedMemory createOrOpen(std::string_view name, std::size_t size);

        /// Creates a new mapping at an exact virtual address, replacing a caller-owned reserved placeholder.
        static SharedMemory createNewAt(const char* name, std::size_t size, void* requestedAddress);

        /// Creates a new mapping at an exact virtual address, replacing a caller-owned reserved placeholder.
        static SharedMemory createNewAt(std::string_view name, std::size_t size, void* requestedAddress);

        /// Opens an existing mapping at an exact virtual address, replacing a caller-owned reserved placeholder.
        static SharedMemory openExistingAt(const char* name, std::size_t size, void* requestedAddress);

        /// Opens an existing mapping at an exact virtual address, replacing a caller-owned reserved placeholder.
        static SharedMemory openExistingAt(std::string_view name, std::size_t size, void* requestedAddress);

        /// Creates or opens a mapping at an exact virtual address, replacing a caller-owned reserved placeholder.
        /// The process that creates the object owns the name and unlinks/removes it on destruction.
        static SharedMemory createOrOpenAt(const char* name, std::size_t size, void* requestedAddress);

        /// Creates or opens a mapping at an exact virtual address, replacing a caller-owned reserved placeholder.
        /// The process that creates the object owns the name and unlinks/removes it on destruction.
        static SharedMemory createOrOpenAt(std::string_view name, std::size_t size, void* requestedAddress);

        /// Returns a mutable pointer to the mapped bytes.
        void* data() noexcept;

        /// Returns an immutable pointer to the mapped bytes.
        const void* data() const noexcept;

        /// Returns the mapped size in bytes.
        std::size_t size() const noexcept;

        /// Returns true when a mapping is owned.
        bool valid() const noexcept;

        /// Returns true when this handle owns the named object lifetime.
        bool ownsName() const noexcept;

      private:
        friend struct SharedMemoryAccess;

        /// Releases any owned mapping and handle.
        void close() noexcept;

        /// Platform mapping name stored without dynamic allocation.
        std::array<char, 192U> name_;

        /// Mapped memory address.
        void* data_;

        /// Mapped size in bytes.
        std::size_t size_;

        /// Native file or section handle stored as an integer.
        std::intptr_t nativeHandle_;

        /// Native mapping view helper handle for Windows.
        void* mappingHandle_;

        /// True when the process that owns this handle must unlink/remove the named object on close.
        bool unlinkOnClose_;
    };

} // namespace mpcabi::os
