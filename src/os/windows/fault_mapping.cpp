// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Windows fault backend: one process-wide vectored exception handler that maps a committed heap segment when a thread
// touches it. Windows windows are placeholders, which fault on access without any registration.

#include "../fault_backend.hpp"

#include <cstdint>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/heap/detail/fault_registry.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <windows.h>

namespace
{
    LONG CALLBACK mpcabiHeapVectoredHandler(PEXCEPTION_POINTERS exceptionPointers) noexcept
    {
        if ((exceptionPointers != nullptr) && (exceptionPointers->ExceptionRecord != nullptr) &&
            (exceptionPointers->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) &&
            (exceptionPointers->ExceptionRecord->NumberParameters >= 2U))
        {
            void* const faultAddress = mpcabi::detail::pointerFromAddress<void>(
                static_cast<std::uintptr_t>(exceptionPointers->ExceptionRecord->ExceptionInformation[1]));
            using mpcabi::heap::detail::FaultAddressResolution;
            const FaultAddressResolution resolution = mpcabi::heap::detail::resolveFaultAddress(faultAddress);
            if ((resolution == FaultAddressResolution::Mapped) || (resolution == FaultAddressResolution::AlreadyMapped))
            {
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    /// Guards gReferences and gHandler. Unlike an MSVC std::mutex it has no destructor, so it works until the process
    /// ends.
    SRWLOCK gBackendLock = SRWLOCK_INIT;

    /// Backend references held in this process.
    std::uint32_t gReferences = 0U;

    /// The installed handler while gReferences is non-zero.
    void* gHandler = nullptr;

    /// Holds gBackendLock while it lives.
    class BackendLockGuard final
    {
      public:
        BackendLockGuard() noexcept
        {
            ::AcquireSRWLockExclusive(&gBackendLock);
        }

        ~BackendLockGuard() noexcept
        {
            ::ReleaseSRWLockExclusive(&gBackendLock);
        }

        BackendLockGuard(const BackendLockGuard&) = delete;
        BackendLockGuard& operator=(const BackendLockGuard&) = delete;
    };
} // namespace

namespace mpcabi::heap
{
    MPCABI_BEGIN_NAMESPACE

    FaultMappingBackend configuredFaultMappingBackend() noexcept
    {
        return FaultMappingBackend::WindowsVeh;
    }

    bool faultMappingBackendAvailable() noexcept
    {
        return true;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap

namespace mpcabi::heap::detail
{
    MPCABI_BEGIN_NAMESPACE

    const char* faultBackendName() noexcept
    {
        return "vectored exception handler";
    }

    FaultBackendMode activeFaultBackendMode() noexcept
    {
        const BackendLockGuard lock{};
        return (gReferences != 0U) ? FaultBackendMode::VectoredExceptionHandler : FaultBackendMode::NotRunning;
    }

    bool acquireFaultBackend(int& error) noexcept
    {
        error = 0;
        const BackendLockGuard lock{};
        if (gReferences == 0U)
        {
            gHandler = ::AddVectoredExceptionHandler(1U, &mpcabiHeapVectoredHandler);
            if (gHandler == nullptr)
            {
                const DWORD code = ::GetLastError();
                error = static_cast<int>((code == ERROR_SUCCESS) ? ERROR_NOT_ENOUGH_MEMORY : code);
                return false;
            }
        }
        ++gReferences;
        return true;
    }

    void releaseFaultBackend() noexcept
    {
        const BackendLockGuard lock{};
        if (gReferences == 0U)
        {
            return;
        }
        --gReferences;
        if (gReferences == 0U)
        {
            static_cast<void>(::RemoveVectoredExceptionHandler(gHandler));
            gHandler = nullptr;
        }
    }

    bool attachFaultWindow(void* const base, const std::size_t bytes, int& error) noexcept
    {
        static_cast<void>(base);
        static_cast<void>(bytes);
        error = 0;
        return true;
    }

    void detachFaultWindow(void* const base, const std::size_t bytes) noexcept
    {
        static_cast<void>(base);
        static_cast<void>(bytes);
    }

    bool reattachFaultRange(void* const address, const std::size_t bytes) noexcept
    {
        static_cast<void>(address);
        static_cast<void>(bytes);
        return true;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap::detail
