// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements fault_mapping.cpp.

#include <csignal>
#include <cstdint>
#include <mutex>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/heap/fault_mapping.hpp>

#include "../fault_mapping_guard_helpers.hpp"

namespace
{
    /// Previous SIGSEGV action restored by the process guard.
    struct sigaction gPreviousSegvAction
    {
    };

    /// Previous SIGBUS action restored by the process guard.
    struct sigaction gPreviousBusAction
    {
    };

    /// Protects process-global signal handler installation state.
    std::mutex gInstallMutex{};

    /// Number of live guards that expect the signal hooks to remain installed.
    std::uint32_t gInstallReferences = 0U;

    /// Chains a signal to the action that was installed before the shared-heap hook.
    bool callPreviousSignalAction(const struct sigaction& previous, const int signalNumber, siginfo_t* const info,
                                  void* const context) noexcept
    {
        if ((previous.sa_flags & SA_SIGINFO) != 0)
        {
            if (previous.sa_sigaction != nullptr)
            {
                previous.sa_sigaction(signalNumber, info, context);
                return true;
            }
            return false;
        }
        if ((previous.sa_handler != nullptr) && (previous.sa_handler != SIG_DFL) &&
            (previous.sa_handler != SIG_IGN))
        {
            previous.sa_handler(signalNumber);
            return true;
        }
        return false;
    }

    /// SIGSEGV/SIGBUS hook used to observe fault addresses for lazy shared heap mapping.
    void sharedHeapSignalHandler(const int signalNumber, siginfo_t* const info, void* const context) noexcept
    {
        void* const faultAddress = (info != nullptr) ? info->si_addr : nullptr;
        const mpcabi::heap::FaultAddressResolution resolution = mpcabi::heap::resolveFaultAddress(faultAddress);
        if ((resolution == mpcabi::heap::FaultAddressResolution::MappedCommittedRange) ||
            (resolution == mpcabi::heap::FaultAddressResolution::AlreadyMappedCommittedRange))
        {
            return;
        }
        if ((signalNumber == SIGSEGV) && callPreviousSignalAction(gPreviousSegvAction, signalNumber, info, context))
        {
            return;
        }
        if ((signalNumber == SIGBUS) && callPreviousSignalAction(gPreviousBusAction, signalNumber, info, context))
        {
            return;
        }
        ::signal(signalNumber, SIG_DFL);
        static_cast<void>(::raise(signalNumber));
    }

    /// Restores the previous process signal handlers when the final guard is destroyed.
    void releaseSignalHookReference() noexcept
    {
        const std::lock_guard<std::mutex> guard{gInstallMutex};
        if (gInstallReferences == 0U)
        {
            return;
        }
        --gInstallReferences;
        if (gInstallReferences == 0U)
        {
            static_cast<void>(::sigaction(SIGSEGV, &gPreviousSegvAction, nullptr));
            static_cast<void>(::sigaction(SIGBUS, &gPreviousBusAction, nullptr));
        }
    }
} // namespace

namespace mpcabi::heap
{

    /// \brief Implements configuredFaultMappingBackend.
    FaultMappingBackend configuredFaultMappingBackend() noexcept
    {
        return FaultMappingBackend::PosixSignal;
    }

    /// \brief Implements faultMappingBackendAvailable.
    bool faultMappingBackendAvailable() noexcept
    {
        return true;
    }

    /// \brief Implements FaultMappingGuard::FaultMappingGuard.
    FaultMappingGuard::FaultMappingGuard() noexcept : token_{nullptr}
    {
        const std::lock_guard<std::mutex> guard{gInstallMutex};
        if (gInstallReferences != 0U)
        {
            ++gInstallReferences;
            token_ = mpcabi::detail::nonDereferenceableSentinel();
            return;
        }
        struct sigaction action
        {
        };
        action.sa_sigaction = &sharedHeapSignalHandler;
        action.sa_flags = SA_SIGINFO;
        static_cast<void>(::sigemptyset(&action.sa_mask));
        if (::sigaction(SIGSEGV, &action, &gPreviousSegvAction) != 0)
        {
            return;
        }
        if (::sigaction(SIGBUS, &action, &gPreviousBusAction) != 0)
        {
            static_cast<void>(::sigaction(SIGSEGV, &gPreviousSegvAction, nullptr));
            return;
        }
        gInstallReferences = 1U;
        token_ = mpcabi::detail::nonDereferenceableSentinel();
    }

    /// \brief Implements FaultMappingGuard::FaultMappingGuard.
    FaultMappingGuard::~FaultMappingGuard() noexcept
    {
        if (token_ != nullptr)
        {
            releaseSignalHookReference();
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
                releaseSignalHookReference();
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
