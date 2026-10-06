// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements fault_mapping.cpp.

#include <mpcabi/detail/address.hpp>
#include <mpcabi/heap/fault_mapping.hpp>

#include "../fault_mapping_guard_helpers.hpp"

#include <cstdint>
#include <windows.h>

namespace
{
    /// Vectored exception handler used for shared heap fault mapping.
    LONG CALLBACK mpcabiHeapVectoredHandler(PEXCEPTION_POINTERS exceptionPointers) noexcept
    {
        if ((exceptionPointers != nullptr) && (exceptionPointers->ExceptionRecord != nullptr) &&
            (exceptionPointers->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) &&
            (exceptionPointers->ExceptionRecord->NumberParameters >= 2U))
        {
            void* const faultAddress = mpcabi::detail::pointerFromAddress<void>(
                static_cast<std::uintptr_t>(exceptionPointers->ExceptionRecord->ExceptionInformation[1]));
            const mpcabi::heap::FaultAddressResolution resolution = mpcabi::heap::resolveFaultAddress(faultAddress);
            if ((resolution == mpcabi::heap::FaultAddressResolution::MappedCommittedRange) ||
                (resolution == mpcabi::heap::FaultAddressResolution::AlreadyMappedCommittedRange))
            {
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
} // namespace

namespace mpcabi::heap
{

    /// \brief Implements configuredFaultMappingBackend.
    FaultMappingBackend configuredFaultMappingBackend() noexcept
    {
        return FaultMappingBackend::WindowsVeh;
    }

    /// \brief Implements faultMappingBackendAvailable.
    bool faultMappingBackendAvailable() noexcept
    {
        return true;
    }

    /// \brief Implements FaultMappingGuard::FaultMappingGuard.
    FaultMappingGuard::FaultMappingGuard() noexcept
        : token_{::AddVectoredExceptionHandler(1U, &mpcabiHeapVectoredHandler)}
    {
    }

    /// \brief Implements FaultMappingGuard::FaultMappingGuard.
    FaultMappingGuard::~FaultMappingGuard() noexcept
    {
        if (token_ != nullptr)
        {
            static_cast<void>(::RemoveVectoredExceptionHandler(token_));
            token_ = nullptr;
        }
    }

    /// \brief Implements FaultMappingGuard::FaultMappingGuard.
    FaultMappingGuard::FaultMappingGuard(FaultMappingGuard&& other) noexcept : token_{nullptr}
    {
        moveFaultMappingGuardToken(*this, other);
    }

    /// \brief Implements FaultMappingGuard assignment operator.
    FaultMappingGuard& FaultMappingGuard::operator=(FaultMappingGuard&& other) noexcept
    {
        if (this != &other)
        {
            if (token_ != nullptr)
            {
                static_cast<void>(::RemoveVectoredExceptionHandler(token_));
            }
            moveFaultMappingGuardToken(*this, other);
        }
        return *this;
    }

    /// \brief Implements installed.
    bool FaultMappingGuard::installed() const noexcept
    {
        return faultMappingGuardInstalled(*this);
    }

} // namespace mpcabi::heap
