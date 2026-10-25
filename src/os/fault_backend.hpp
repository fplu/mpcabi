// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The process-wide fault backend that maps heap segments when a thread touches them: the Windows vectored exception
// handler (windows/fault_mapping.cpp), the POSIX SIGSEGV hook (posix/fault_mapping.cpp) or the Linux userfaultfd
// service (linux/fault_mapping_userfaultfd.cpp). A build compiles one of them, chosen by the platform and
// MPCABI_LINUX_FAULT_BACKEND; FaultMappingGuard and the heap registry are its only callers.

#pragma once

#include <cstddef>
#include <mpcabi/config.hpp>

namespace mpcabi::heap::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Name of the backend for messages, such as "userfaultfd".
    const char* faultBackendName() noexcept;

    /// `error` of acquireFaultBackend when the process populates every new mapping (mlockall(MCL_FUTURE)), which no
    /// errno value describes: a populated page never faults, so userfaultfd would not see it.
    constexpr int LockedFutureMappingsError = -1;

    /// Takes one reference on the backend; the first reference installs it. False with `error` set to the errno or
    /// GetLastError() value of the failed call, or to LockedFutureMappingsError, when it cannot run. Thread-safe; never
    /// call it on the fault path. Call it before reserving a window: userfaultfd checks here that new mappings are not
    /// populated at once.
    bool acquireFaultBackend(int& error) noexcept;

    /// Drops one reference; the last one removes the backend. Detach every window first.
    void releaseFaultBackend() noexcept;

    /// Makes the backend serve faults in the window [base, base + bytes). Call it while holding a reference and
    /// before any segment view replaces part of the window: userfaultfd registers the inaccessible window, then makes
    /// it read-write, and a registered range must never hold a shared mapping. False with `error` set when the backend
    /// refuses the window.
    bool attachFaultWindow(void* base, std::size_t bytes, int& error) noexcept;

    /// Stops serving the window before its segment views are unmapped. userfaultfd first makes the whole window
    /// inaccessible, then unregisters it, so a thread that touches it afterwards gets SIGSEGV instead of a private
    /// zero page.
    void detachFaultWindow(void* base, std::size_t bytes) noexcept;

    /// Serves [address, address + bytes) again after a segment view there was replaced by a fresh inaccessible
    /// reservation. userfaultfd registers the range, then makes it read-write, so no touch in between gets a private
    /// zero page, and checks that its first page is not resident (populated pages never fault); the other backends need
    /// nothing. False when a step fails: the range is then inaccessible, so a touch faults instead of reading zeros.
    bool reattachFaultRange(void* address, std::size_t bytes) noexcept;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap::detail
