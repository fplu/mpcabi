// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// The fault backend that maps a heap segment into a process when a thread first touches it.

#pragma once

#include <mpcabi/config.hpp>

namespace mpcabi::heap
{
    MPCABI_BEGIN_NAMESPACE

    /// Fault backend selected at build time.
    enum class FaultMappingBackend
    {
        /// POSIX SIGSEGV handler (MPCABI_LINUX_FAULT_BACKEND=signal). It is not installed again after the application
        /// sets SIGSEGV to SIG_DFL or SIG_IGN, so a touch of a segment that this process has not mapped then ends the
        /// process. The default, LinuxUserfaultfd, is unaffected.
        PosixSignal,

        /// Linux userfaultfd service thread (MPCABI_LINUX_FAULT_BACKEND=userfaultfd, the Linux default).
        LinuxUserfaultfd,

        /// Windows vectored exception handler.
        WindowsVeh
    };

    /// The backend this build compiles in, whether or not it can run on this host (faultMappingBackendAvailable()).
    MPCABI_API FaultMappingBackend configuredFaultMappingBackend() noexcept;

    /// True when the backend can run on this host. userfaultfd tries to create a descriptor, which the kernel's policy
    /// may refuse, and is unavailable while mlockall(MCL_FUTURE) is in effect, which populates memory as it is mapped:
    /// a populated page never faults. The signal and Windows backends return true; a Windows heap also needs the
    /// placeholder mappings of Windows 10 version 1803.
    [[nodiscard]] MPCABI_API bool faultMappingBackendAvailable() noexcept;

    /// One reference on the process-wide fault backend. The first reference in a process installs the backend and the
    /// last one removes it, except a SIGSEGV hook that another handler replaced since: that handler may chain to it, so
    /// it stays and is not installed again. Heaps take their own reference, so a guard only keeps the backend running
    /// between heaps. Thread-safe.
    class MPCABI_API FaultMappingGuard final
    {
      public:
        /// Takes a reference; installed() is false when the backend cannot be installed on this host.
        FaultMappingGuard() noexcept;

        /// Drops the reference.
        ~FaultMappingGuard() noexcept;

        FaultMappingGuard(const FaultMappingGuard&) = delete;
        FaultMappingGuard& operator=(const FaultMappingGuard&) = delete;

        FaultMappingGuard(FaultMappingGuard&& other) noexcept;

        /// Drops this guard's reference, then takes over the other's.
        FaultMappingGuard& operator=(FaultMappingGuard&& other) noexcept;

        /// True while this guard holds a reference, so the backend runs.
        [[nodiscard]] bool installed() const noexcept;

      private:
        /// Non-null while this guard holds a reference.
        void* token_;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap
