// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Reserved address ranges that fixed-address shared-memory views replace.

#pragma once

#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    /// Owns a reserved range of this process's address space. SharedMemory's fixed-address factories and
    /// mapSharedMemoryAtNoThrow replace parts of it with views; closing those views gives the parts back, so the
    /// window owns its whole range until it is destroyed.
    ///
    /// The reservation, like a range that a view gives back, is inaccessible and not charged against the commit
    /// limit. POSIX: private memory mapped with MAP_NORESERVE, which the userfaultfd backend makes read-write once it
    /// has registered a heap's window; strict overcommit (vm.overcommit_memory = 2) ignores the flag and charges it
    /// then. Windows: placeholders.
    class MPCABI_API VirtualAddressWindow final
    {
      public:
        VirtualAddressWindow() noexcept;

        /// Releases the range. Unmap every view inside it first: Windows cannot release a range that still holds a
        /// view, and POSIX unmaps the whole range, views included.
        ~VirtualAddressWindow() noexcept;

        VirtualAddressWindow(const VirtualAddressWindow&) = delete;
        VirtualAddressWindow& operator=(const VirtualAddressWindow&) = delete;

        VirtualAddressWindow(VirtualAddressWindow&& other) noexcept;

        /// Releases this window's range first, as the destructor does.
        VirtualAddressWindow& operator=(VirtualAddressWindow&& other) noexcept;

        /// Reserves `bytes` anywhere. Windows: when 0 < granuleBytes < bytes, the range is split into placeholders of
        /// `granuleBytes` (the last one may be smaller), so a view of exactly one granule replaces a placeholder
        /// without splitting it; heaps pass their segment size. POSIX ignores `granuleBytes`. Throws os::Error.
        static VirtualAddressWindow reserve(std::size_t bytes, std::size_t granuleBytes = 0U);

        /// As reserve(), at exactly `requestedAddress`; a range that cannot be had fails with
        /// ErrorKind::AddressUnavailable. Windows needs a 64 KiB aligned address.
        static VirtualAddressWindow reserveAt(void* requestedAddress, std::size_t bytes, std::size_t granuleBytes = 0U);

        void* base() noexcept;

        const void* base() const noexcept;

        std::size_t size() const noexcept;

        /// True when the window owns a range.
        bool valid() const noexcept;

      private:
        friend struct VirtualAddressWindowAccess;

        void close() noexcept;

        void* base_;

        std::size_t size_;
    };

    /// True when shared-memory views can replace part of a reserved range without unmapping it first (Windows
    /// placeholders). POSIX returns false: MAP_FIXED replaces the reservation in one call, but closing the view has
    /// to map a new reservation over the range.
    MPCABI_API bool supportsAtomicSharedMappingReplacement() noexcept;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
