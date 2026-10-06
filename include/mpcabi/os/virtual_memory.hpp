// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Advanced support API used by mpcabi.

#pragma once

#include <cstddef>
#include <cstdint>

namespace mpcabi::os
{

    /// Owns a reserved virtual-address window.
    class VirtualAddressWindow final
    {
      public:
        /// Creates an empty window.
        VirtualAddressWindow() noexcept;

        /// Releases the reserved window.
        ~VirtualAddressWindow() noexcept;

        VirtualAddressWindow(const VirtualAddressWindow&) = delete;
        VirtualAddressWindow& operator=(const VirtualAddressWindow&) = delete;

        /// Moves a window.
        VirtualAddressWindow(VirtualAddressWindow&& other) noexcept;

        /// Move-assigns a window.
        VirtualAddressWindow& operator=(VirtualAddressWindow&& other) noexcept;

        /// Reserves a process-local virtual address range.
        static VirtualAddressWindow reserve(std::size_t bytes);

        /// Reserves a process-local virtual address range at an exact address.
        static VirtualAddressWindow reserveAt(void* requestedAddress, std::size_t bytes);

        /// Returns the reserved base address.
        void* base() noexcept;

        /// Returns the reserved base address.
        const void* base() const noexcept;

        /// Returns the reserved byte size.
        std::size_t size() const noexcept;

        /// Returns true when the window owns an address reservation.
        bool valid() const noexcept;

      private:
        friend struct VirtualAddressWindowAccess;

        /// Releases the reservation.
        void close() noexcept;

        /// Reserved base address.
        void* base_;

        /// Reserved byte size.
        std::size_t size_;
    };

    /// Reports whether this platform wrapper can atomically replace reserved placeholders with shared mappings.
    bool supportsAtomicSharedMappingReplacement() noexcept;

} // namespace mpcabi::os
