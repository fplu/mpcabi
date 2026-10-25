// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// POSIX signal fault backend: a SIGSEGV hook, installed once per process, that maps a committed heap segment when a
// thread touches it. Its windows are inaccessible reservations, which fault without any registration. Every other
// SIGSEGV goes to the action the hook replaced, run as the kernel would have run it.

#include "../fault_backend.hpp"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <mpcabi/heap/detail/fault_registry.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <mutex>
#include <pthread.h>
#include <type_traits>

namespace
{
    using mpcabi::heap::detail::FaultAddressResolution;

    /// Guards gReferences, gHookInChain and gPreviousAction.
    std::mutex gInstallMutex{};
    static_assert(std::is_trivially_destructible<std::mutex>::value,
                  "the install mutex must outlive every static destructor");

    /// Backend references held in this process.
    std::uint32_t gReferences = 0U;

    /// True from the hook's installation until a last reference restores the replaced action. A first reference never
    /// installs the hook again while it is true, so a newer handler's chain to it cannot loop, and SIG_DFL or SIG_IGN
    /// that the application set over it stays.
    bool gHookInChain = false;

    /// The SIGSEGV action the hook replaced. Written under gInstallMutex as the hook is installed; the hook only reads
    /// it.
    struct sigaction gPreviousAction
    {
    };

    /// Set when a SIGSEGV went to a previous action with SA_RESETHAND: the kernel resets such an action to SIG_DFL on
    /// its first delivery, so every later SIGSEGV treats it as SIG_DFL.
    std::atomic<bool> gPreviousActionReset{false};

    static_assert(std::atomic<bool>::is_always_lock_free, "the SIGSEGV hook reads atomics in a signal handler");

    void sharedHeapSignalHandler(int signalNumber, siginfo_t* info, void* context) noexcept;

    /// True when `flag` is set in the sa_flags of `action`, an int, while SA_RESETHAND does not fit in one.
    bool hasFlag(const struct sigaction& action, const unsigned int flag) noexcept
    {
        return (static_cast<unsigned int>(action.sa_flags) & flag) != 0U;
    }

    bool isHook(const struct sigaction& action) noexcept
    {
        return hasFlag(action, SA_SIGINFO) && (action.sa_sigaction == &sharedHeapSignalHandler);
    }

    /// The action the hook gives a SIGSEGV that is no heap fault: the replaced one, or SIG_DFL once an SA_RESETHAND
    /// action was delivered. Marks such an action as delivered, since the caller delivers it.
    struct sigaction previousActionForDelivery() noexcept
    {
        struct sigaction previous = gPreviousAction;
        if (hasFlag(previous, SA_RESETHAND) && gPreviousActionReset.exchange(true, std::memory_order_acq_rel))
        {
            previous.sa_handler = SIG_DFL;
            previous.sa_flags = 0;
        }
        return previous;
    }

    /// True when `action` names a function, not SIG_DFL or SIG_IGN. sa_handler and sa_sigaction share storage, so
    /// this holds with SA_SIGINFO too.
    bool hasHandlerFunction(const struct sigaction& action) noexcept
    {
        return (action.sa_handler != SIG_DFL) && (action.sa_handler != SIG_IGN);
    }

    /// Runs the function of `previous` as the kernel would have: its sa_mask added to the thread's mask, and the
    /// signal itself blocked unless it has SA_NODEFER, also when the hook was reached through a newer handler's chain.
    /// The hook already runs with every asynchronous signal blocked.
    void callPreviousHandler(const struct sigaction& previous, const int signalNumber, siginfo_t* const info,
                             void* const context) noexcept
    {
        sigset_t blocked = previous.sa_mask;
        if (!hasFlag(previous, SA_NODEFER))
        {
            static_cast<void>(::sigaddset(&blocked, signalNumber));
        }
        sigset_t restore;
        const bool masked = ::pthread_sigmask(SIG_BLOCK, &blocked, &restore) == 0;
        if (masked && hasFlag(previous, SA_NODEFER))
        {
            sigset_t self;
            static_cast<void>(::sigemptyset(&self));
            static_cast<void>(::sigaddset(&self, signalNumber));
            static_cast<void>(::pthread_sigmask(SIG_UNBLOCK, &self, nullptr));
        }
        if (hasFlag(previous, SA_SIGINFO))
        {
            previous.sa_sigaction(signalNumber, info, context);
        }
        else
        {
            previous.sa_handler(signalNumber);
        }
        if (masked)
        {
            static_cast<void>(::pthread_sigmask(SIG_SETMASK, &restore, nullptr));
        }
    }

    /// Gives a SIGSEGV that is no heap fault to the action the hook replaced. `userSent`: kill, tgkill or sigqueue
    /// sent it, so returning from the hook re-executes nothing.
    void passToPreviousAction(const int signalNumber, siginfo_t* const info, void* const context,
                              const bool userSent) noexcept
    {
        const struct sigaction previous = previousActionForDelivery();
        if (hasHandlerFunction(previous))
        {
            callPreviousHandler(previous, signalNumber, info, context);
            return;
        }
        if (userSent && (previous.sa_handler == SIG_IGN))
        {
            return;
        }
        // SIG_DFL, or SIG_IGN for a real fault, which the kernel does not ignore either.
        struct sigaction defaultAction
        {
        };
        defaultAction.sa_handler = SIG_DFL;
        static_cast<void>(::sigemptyset(&defaultAction.sa_mask));
        static_cast<void>(::sigaction(signalNumber, &defaultAction, nullptr));
        if (userSent)
        {
            // Blocked while the hook runs, then delivered with the default action.
            static_cast<void>(::raise(signalNumber));
        }
        // A real fault: the faulting instruction runs again once the hook returns and faults with the default action,
        // so a core dump shows it.
    }

    /// Maps the segment that holds the fault address, or passes the signal on.
    void sharedHeapSignalHandler(const int signalNumber, siginfo_t* const info, void* const context) noexcept
    {
        // The interrupted code may be about to read errno; mapping a segment may change it.
        const int savedErrno = errno;
        // A fault has a positive si_code. kill, tgkill and sigqueue send zero or less, and in their siginfo the bytes
        // of si_addr hold the sender's pid and uid, which may happen to name heap memory.
        const bool userSent = (info == nullptr) || (info->si_code <= 0);
        if (!userSent)
        {
            const FaultAddressResolution resolution = mpcabi::heap::detail::resolveFaultAddress(info->si_addr);
            if ((resolution == FaultAddressResolution::Mapped) || (resolution == FaultAddressResolution::AlreadyMapped))
            {
                errno = savedErrno;
                return;
            }
        }
        passToPreviousAction(signalNumber, info, context, userSent);
        errno = savedErrno;
    }

    /// Makes the hook the SIGSEGV action and saves the action it replaces. False with `error` set on failure.
    bool installHook(int& error) noexcept
    {
        struct sigaction hook
        {
        };
        hook.sa_sigaction = &sharedHeapSignalHandler;
        // SA_ONSTACK: a fault from a stack overflow reaches the hook, and through it the previous handler, on the
        // thread's alternate stack, as it would without the hook.
        hook.sa_flags = SA_SIGINFO | SA_ONSTACK;
        mpcabi::heap::detail::asynchronousSignals(hook.sa_mask);
        struct sigaction previous
        {
        };
        if (::sigaction(SIGSEGV, nullptr, &previous) != 0)
        {
            error = errno;
            return false;
        }
        // Saved before the hook is installed, so the hook never reads an unset action.
        gPreviousAction = previous;
        gPreviousActionReset.store(false, std::memory_order_release);
        struct sigaction replaced
        {
        };
        if (::sigaction(SIGSEGV, &hook, &replaced) != 0)
        {
            error = errno;
            return false;
        }
        // NOLINTNEXTLINE(bugprone-suspicious-memory-comparison): unequal padding only rewrites an equal action
        if (std::memcmp(&replaced, &previous, sizeof(replaced)) != 0)
        {
            // Another thread changed the action in between; the hook replaced that one.
            gPreviousAction = replaced;
        }
        return true;
    }

    /// Restores the replaced action when the hook is still the SIGSEGV action. Otherwise a newer handler may chain to
    /// the hook, which then stays in the chain.
    void removeHook() noexcept
    {
        struct sigaction current
        {
        };
        if ((::sigaction(SIGSEGV, nullptr, &current) != 0) || (!isHook(current)))
        {
            return;
        }
        struct sigaction restored = gPreviousAction;
        if (hasFlag(restored, SA_RESETHAND) && gPreviousActionReset.load(std::memory_order_acquire))
        {
            // Delivered once through the hook: the kernel would have reset it to SIG_DFL then.
            restored.sa_handler = SIG_DFL;
            restored.sa_flags = 0;
            static_cast<void>(::sigemptyset(&restored.sa_mask));
        }
        if (::sigaction(SIGSEGV, &restored, nullptr) == 0)
        {
            gHookInChain = false;
        }
    }
} // namespace

namespace mpcabi::heap
{
    MPCABI_BEGIN_NAMESPACE

    FaultMappingBackend configuredFaultMappingBackend() noexcept
    {
        return FaultMappingBackend::PosixSignal;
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
        return "SIGSEGV handler";
    }

    FaultBackendMode activeFaultBackendMode() noexcept
    {
        const std::lock_guard<std::mutex> lock{gInstallMutex};
        return (gReferences != 0U) ? FaultBackendMode::SignalHandler : FaultBackendMode::NotRunning;
    }

    bool acquireFaultBackend(int& error) noexcept
    {
        error = 0;
        const std::lock_guard<std::mutex> lock{gInstallMutex};
        if ((gReferences == 0U) && (!gHookInChain))
        {
            if (!installHook(error))
            {
                return false;
            }
            gHookInChain = true;
        }
        ++gReferences;
        return true;
    }

    void releaseFaultBackend() noexcept
    {
        const std::lock_guard<std::mutex> lock{gInstallMutex};
        if (gReferences == 0U)
        {
            return;
        }
        --gReferences;
        if (gReferences == 0U)
        {
            removeHook();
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
