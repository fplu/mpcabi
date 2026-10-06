// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from fault_mapping.hpp.

#pragma once

#include <cstddef>
#include <cstdint>

namespace mpcabi::heap
{

    struct HeapControlBlock;

    /// Describes how a process fault address relates to registered heap windows.
    enum class FaultAddressResolution
    {
        /// The address is not inside any registered shared-heap virtual window.
        NotInRegisteredHeap,

        /// The address is inside a registered heap window, but no shared segment owns that range yet.
        InReservedButUncommitted,

        /// The address is inside a committed shared segment that was already mapped in this process.
        AlreadyMappedCommittedRange,

        /// The address is inside a committed shared segment and the resolver mapped it in this process.
        MappedCommittedRange,

        /// The address is inside a committed shared segment, but mapping it failed.
        MappingFailed,

        /// The registry cannot accept more shared heaps.
        RegistryFull
    };

    /// Describes one registered raw-pointer heap window.
    struct FaultMappedHeapWindow final
    {
        /// Base address of the raw-pointer virtual heap window.
        void* baseAddress;

        /// Total reserved byte size of the virtual heap window.
        std::size_t reservedBytes;

        /// Byte size of one segment-backed committed range.
        std::size_t segmentBytes;

        /// Maximum number of segments inside the window.
        std::size_t maxSegments;

        /// Number of leading segments already mapped by the owning heap handle.
        std::size_t mappedSegments;
    };

    /// Identifies the compiled fault mapping backend.
    enum class FaultMappingBackend
    {
        /// POSIX SIGSEGV/SIGBUS handler backend.
        PosixSignal,

        /// Linux userfaultfd service-thread backend.
        LinuxUserfaultfd,

        /// Windows vectored exception handler backend.
        WindowsVeh
    };

    /// Returns the backend selected at compile time.
    FaultMappingBackend configuredFaultMappingBackend() noexcept;

    /// Returns true when the selected backend can be installed on this host.
    bool faultMappingBackendAvailable() noexcept;

    /// Installs process fault hooks used by the shared heap address window layer.
    class FaultMappingGuard final
    {
      public:
        /// Installs the process handler when the platform supports it.
        FaultMappingGuard() noexcept;

        /// Uninstalls the process handler when this guard owns it.
        ~FaultMappingGuard() noexcept;

        FaultMappingGuard(const FaultMappingGuard&) = delete;
        FaultMappingGuard& operator=(const FaultMappingGuard&) = delete;

        /// Moves a guard.
        FaultMappingGuard(FaultMappingGuard&& other) noexcept;

        /// Move-assigns a guard.
        FaultMappingGuard& operator=(FaultMappingGuard&& other) noexcept;

        /// Returns true when a handler was installed.
        bool installed() const noexcept;

      private:
        friend struct FaultMappingGuardAccess;

        /// Native handler token.
        void* token_;
    };

    /// Registers a heap window as a possible raw-pointer fault target.
    FaultAddressResolution registerFaultMappedHeap(const char* heapName, HeapControlBlock& control) noexcept;

    /// Unregisters a previously registered heap window.
    void unregisterFaultMappedHeap(const HeapControlBlock& control) noexcept;

    /// Records that a committed segment is already mapped by an owning heap handle.
    void noteFaultMappedSegment(const HeapControlBlock& control, std::size_t segmentIndex) noexcept;

    /// Returns how an address relates to registered heap windows without creating a mapping.
    FaultAddressResolution probeFaultAddress(const void* address) noexcept;

    /// Resolves a fault address by mapping its committed segment when possible.
    FaultAddressResolution resolveFaultAddress(void* address) noexcept;

    /// Copies the currently registered heap windows into caller storage.
    std::size_t snapshotFaultMappedHeapWindows(FaultMappedHeapWindow* windows, std::size_t capacity) noexcept;

    /// Returns the currently registered raw-pointer heap count.
    std::size_t registeredFaultMappedHeapCount() noexcept;

} // namespace mpcabi::heap
