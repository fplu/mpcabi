// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Named shared-memory objects.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/os/name.hpp>
#include <string_view>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    /// A view of a shared-memory object, mapped by mapSharedMemoryAtNoThrow or handed over by SharedMemory::release().
    struct RawSharedMemoryMapping final
    {
        /// Start of the view; null when mapping failed.
        void* data;

        /// Bytes of the view.
        std::size_t size;

        /// Windows section handle, which keeps the object alive; null on POSIX.
        void* mappingHandle;

        /// errno or GetLastError() of the call that failed; 0 on success.
        int error;

        /// The view replaced part of a VirtualAddressWindow, so unmapping gives the range back to the window.
        bool reservedView;
    };

    /// What the range of a reservedView becomes after unmapping; the window owns it either way. POSIX: an inaccessible
    /// reservation in both cases, so a touch faults instead of reading private zero pages. After Reserve, the fault
    /// backend that serves the window makes the range accessible again (userfaultfd registers it first); NoAccess is
    /// for windows the fault backend no longer serves. Windows: a placeholder in both cases.
    enum class RangeAfterUnmap : std::uint8_t
    {
        Reserve,
        NoAccess
    };

    /// Opens the existing object `name` and maps exactly `size` bytes of it over the reserved range [requestedAddress,
    /// requestedAddress + size) of a VirtualAddressWindow. Windows looks for the object in `objectNamespace`; POSIX has
    /// one namespace. Never throws and never allocates; on Linux it calls only open, fstat, mmap and close, so a
    /// SIGSEGV handler that saves errno may call it. On failure `data` is null, `error` holds the cause (EINVAL for an
    /// object smaller than `size` on POSIX) and the range is still reserved; a failed POSIX mmap leaves it
    /// inaccessible, as RangeAfterUnmap::Reserve does. One caller at a time may map into a range.
    MPCABI_API RawSharedMemoryMapping mapSharedMemoryAtNoThrow(const char* name, ObjectNamespace objectNamespace,
                                                               std::size_t size, void* requestedAddress) noexcept;

    /// Unmaps the view; a reservedView's range becomes what `after` says. mappingHandle stays open, so the Windows
    /// section stays alive for a later mapping.
    MPCABI_API void unmapViewNoThrow(RawSharedMemoryMapping& mapping, RangeAfterUnmap after) noexcept;

    /// unmapViewNoThrow, then closes the Windows section handle.
    MPCABI_API void unmapSharedMemoryNoThrow(RawSharedMemoryMapping& mapping,
                                             RangeAfterUnmap after = RangeAfterUnmap::Reserve) noexcept;

    /// POSIX: removes the name of object `name` (shm_unlink), so later opens fail while existing mappings stay valid;
    /// false when that fails. Windows: does nothing and returns true, because a section's name lives while any process
    /// holds a handle to it.
    MPCABI_API bool unlinkSharedMemory(const char* name) noexcept;

    /// Options of the SharedMemory factories.
    struct SharedMemoryOptions final
    {
        /// Namespace (Windows) and permissions of the object.
        ObjectAccess access{};

        /// POSIX: allocate every page with posix_fallocate when creating, so a full /dev/shm makes creation fail
        /// instead of raising SIGBUS on first touch. Windows sections are always committed at creation.
        bool preallocate = true;

        /// POSIX: keep the descriptor open after mapping, for LivenessToken and PeerWatch. The default closes it.
        bool keepDescriptor = false;
    };

    /// Owns one named shared-memory mapping.
    ///
    /// Names must pass isValidSharedObjectName(): a user-supplied name may carry a suffix of up to
    /// MaxDerivedNameSuffixLength characters. The factories throw os::Error for any other name.
    ///
    /// Creation sizes the object exactly (Windows rounds the section up to whole pages). Opening an existing object
    /// maps all of it and requires at least the size the caller asks for; size() then reports the object size, rounded
    /// up to whole pages on Windows, where the exact size is not recorded. Callers that need the exact layout size
    /// store it in their own header and validate it after opening. The fixed-address factories map exactly the
    /// requested size; closing the handle gives the range back to the window (inaccessible on POSIX, see
    /// RangeAfterUnmap).
    ///
    /// Name lifetime differs per platform. POSIX: the name exists until the creating handle removes it (destructor or
    /// unlinkName()); handles that still map the object keep using it, but nobody can open it by name any more.
    /// Windows: a section and its name exist while any process holds a handle to it, whoever created it. When the
    /// creator closes first, openers keep the name alive, so a new createNew of that name fails with
    /// ErrorKind::AlreadyExists until the last of them closes.
    class MPCABI_API SharedMemory final
    {
      public:
        /// Creates an invalid shared-memory object.
        SharedMemory() noexcept;

        /// Releases the mapping and native handle.
        ~SharedMemory();

        SharedMemory(const SharedMemory&) = delete;
        SharedMemory& operator=(const SharedMemory&) = delete;

        SharedMemory(SharedMemory&& other) noexcept;
        SharedMemory& operator=(SharedMemory&& other) noexcept;

        /// Creates a new object; a taken name fails with ErrorKind::AlreadyExists. POSIX: the destructor removes the
        /// name unless unlinkName() or release() ran first. With atomic publication (O_TMPFILE in /dev/shm, and /proc)
        /// the name appears only once the object has its final mode and size; without it, an opener can find the object
        /// earlier and fail with ErrorKind::SizeMismatch.
        static SharedMemory createNew(const char* name, std::size_t size, const SharedMemoryOptions& options = {});

        /// As createNew(const char*, ...).
        static SharedMemory createNew(std::string_view name, std::size_t size, const SharedMemoryOptions& options = {});

        /// Opens an existing object and maps all of it.
        static SharedMemory openExisting(const char* name, const SharedMemoryOptions& options = {});

        /// Opens an existing object and maps all of it.
        static SharedMemory openExisting(std::string_view name, const SharedMemoryOptions& options = {});

        /// Opens an existing object of at least `minimumSize` bytes and maps all of it.
        static SharedMemory openExisting(const char* name, std::size_t minimumSize,
                                         const SharedMemoryOptions& options = {});

        /// Opens an existing object of at least `minimumSize` bytes and maps all of it.
        static SharedMemory openExisting(std::string_view name, std::size_t minimumSize,
                                         const SharedMemoryOptions& options = {});

        /// Opens the object when it exists and has at least `size` bytes, or creates it. Concurrent callers agree on
        /// one object; on POSIX without atomic publication (see createNew), a caller can also fail with
        /// ErrorKind::SizeMismatch while another creates it. ownsName() tells which handle created it. Name lifetime
        /// as for createNew.
        static SharedMemory createOrOpen(const char* name, std::size_t size, const SharedMemoryOptions& options = {});

        /// As createOrOpen(const char*, ...).
        static SharedMemory createOrOpen(std::string_view name, std::size_t size,
                                         const SharedMemoryOptions& options = {});

        /// createNew, mapped over the reserved range [requestedAddress, requestedAddress + size) of a
        /// VirtualAddressWindow. One caller at a time may map into a given range.
        static SharedMemory createNewAt(const char* name, std::size_t size, void* requestedAddress,
                                        const SharedMemoryOptions& options = {});

        /// As createNewAt(const char*, ...).
        static SharedMemory createNewAt(std::string_view name, std::size_t size, void* requestedAddress,
                                        const SharedMemoryOptions& options = {});

        /// Maps `size` bytes of an existing object over the reserved range [requestedAddress, requestedAddress +
        /// size) of a VirtualAddressWindow.
        static SharedMemory openExistingAt(const char* name, std::size_t size, void* requestedAddress,
                                           const SharedMemoryOptions& options = {});

        /// As openExistingAt(const char*, ...).
        static SharedMemory openExistingAt(std::string_view name, std::size_t size, void* requestedAddress,
                                           const SharedMemoryOptions& options = {});

        /// Start of the mapping.
        void* data() noexcept;

        /// Start of the mapping.
        const void* data() const noexcept;

        /// Mapped bytes: the created size, or the size of the opened object (see the class comment).
        std::size_t size() const noexcept;

        /// Returns true when a mapping is owned.
        bool valid() const noexcept;

        /// True when this handle created the object and neither unlinkName() nor release() ran since. On POSIX the
        /// destructor then removes the name; on Windows it records only the creation.
        bool ownsName() const noexcept;

        /// Object name as given to the factory, without platform prefix; empty for an invalid handle.
        const char* name() const noexcept;

        /// Windows namespace the object was created or opened in.
        ObjectNamespace objectNamespace() const noexcept;

        /// POSIX descriptor kept by SharedMemoryOptions::keepDescriptor, or -1. Always -1 on Windows.
        std::intptr_t nativeDescriptor() const noexcept;

        /// POSIX: removes the name (shm_unlink) while keeping the mapping, so new opens fail and the name can be
        /// reused. Windows: does nothing. Either way ownsName() is false afterwards and the destructor leaves the name
        /// alone.
        void unlinkName() noexcept;

        /// Hands the view, and on Windows the section handle, to the caller without unmapping it or removing the
        /// name: the caller unmaps it with unmapSharedMemoryNoThrow and, as creator, removes the name with
        /// unlinkSharedMemory. A POSIX descriptor kept by keepDescriptor is closed. reservedView tells whether the
        /// view lies in a VirtualAddressWindow. This handle is empty afterwards.
        RawSharedMemoryMapping release() noexcept;

      private:
        friend struct SharedMemoryAccess;

        /// Releases any owned mapping and handle.
        void close() noexcept;

        /// Object name, validated against MaxSharedObjectNameBytes before it is stored.
        std::array<char, MaxSharedObjectNameBytes> name_;

        void* data_;

        std::size_t size_;

        /// POSIX descriptor kept open after mapping, or -1.
        std::intptr_t descriptor_;

        /// Windows section handle.
        void* mappingHandle_;

        /// Windows namespace of the object.
        ObjectNamespace objectNamespace_;

        /// The view replaced part of a VirtualAddressWindow (a fixed-address factory): closing gives the range back to
        /// the window, as a placeholder (Windows) or a fresh inaccessible reservation (POSIX).
        bool placeholderView_;

        /// True when this handle must remove the object name on close (POSIX).
        bool unlinkOnClose_;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
