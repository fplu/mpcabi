// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements fault_mapping_userfaultfd.cpp.

#include <array>
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <limits>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <mpcabi/heap/limits.hpp>
#include <new>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>

#include "../fault_mapping_guard_helpers.hpp"

namespace
{
    /// Exit value used by syscall when userfaultfd is not available.
    constexpr int InvalidFileDescriptor = -1;

    /// Wait timeout used by the userfaultfd service loop.
    constexpr int PollTimeoutMilliseconds = 50;

    /// Maximum number of heap windows registered by one guard instance.
    constexpr std::size_t MaxRegisteredWindows = 16U;

    /// Use baseline userfaultfd flags to avoid depending on optional kernel-header flags.
    constexpr int UserModeOnlyFlag = 0;

    /// Returns the host page size used for userfaultfd wake ranges.
    std::size_t hostPageSize() noexcept
    {
        const long value = ::sysconf(_SC_PAGESIZE);
        if (value <= 0L)
        {
            return 4096U;
        }
        return static_cast<std::size_t>(value);
    }

    /// Creates a configured userfaultfd descriptor, or -1 when unsupported.
    int createUserfaultFd() noexcept
    {
        const long descriptor = ::syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK | UserModeOnlyFlag);
        if ((descriptor < 0L) || (descriptor > static_cast<long>(INT_MAX)))
        {
            return InvalidFileDescriptor;
        }
        const int fd = static_cast<int>(descriptor);
        struct uffdio_api api
        {
        };
        api.api = UFFD_API;
        api.features = 0ULL;
        if (::ioctl(fd, UFFDIO_API, &api) != 0)
        {
            static_cast<void>(::close(fd));
            return InvalidFileDescriptor;
        }
        return fd;
    }

    /// Returns true when multiplying the operands would overflow size_t.
    bool multiplicationOverflows(const std::size_t left, const std::size_t right) noexcept
    {
        return (right != 0U) && (left > (std::numeric_limits<std::size_t>::max() / right));
    }

    /// Result of registering one heap window with userfaultfd.
    enum class WindowRegistrationResult
    {
        /// The window could not be registered even though it needed userfaultfd coverage.
        Failed,

        /// The window has no not-yet-mapped suffix that needs userfaultfd coverage.
        NoRangeNeeded,

        /// The not-yet-mapped suffix was registered successfully.
        Registered
    };

    /// Registers the not-yet-mapped suffix of one heap window.
    WindowRegistrationResult registerWindow(const int fd,
                                            const mpcabi::heap::FaultMappedHeapWindow& window) noexcept
    {
        if ((fd < 0) || (window.baseAddress == nullptr) || (window.reservedBytes == 0U) ||
            (window.segmentBytes == 0U))
        {
            return WindowRegistrationResult::Failed;
        }

        const std::size_t mappedSegments = (window.mappedSegments < window.maxSegments) ? window.mappedSegments
                                                                                       : window.maxSegments;
        if (multiplicationOverflows(mappedSegments, window.segmentBytes) ||
            multiplicationOverflows(window.maxSegments, window.segmentBytes))
        {
            return WindowRegistrationResult::Failed;
        }

        const std::size_t mappedBytes = mappedSegments * window.segmentBytes;
        const std::size_t segmentWindowBytes = window.maxSegments * window.segmentBytes;
        const std::size_t boundedBytes = (window.reservedBytes < segmentWindowBytes) ? window.reservedBytes
                                                                                    : segmentWindowBytes;
        if (mappedBytes >= boundedBytes)
        {
            return WindowRegistrationResult::NoRangeNeeded;
        }

        const std::uintptr_t base = mpcabi::detail::addressFromPointer(window.baseAddress);
        if (base > (std::numeric_limits<std::uintptr_t>::max() - mappedBytes))
        {
            return WindowRegistrationResult::Failed;
        }
        struct uffdio_register registration
        {
        };
        registration.range.start = static_cast<unsigned long>(base + mappedBytes);
        registration.range.len = static_cast<unsigned long>(boundedBytes - mappedBytes);
        registration.mode = UFFDIO_REGISTER_MODE_MISSING;
        if (::ioctl(fd, UFFDIO_REGISTER, &registration) != 0)
        {
            return WindowRegistrationResult::Failed;
        }
        return WindowRegistrationResult::Registered;
    }

    /// Stores one running userfaultfd service.
    struct UserFaultState final
    {
        /// Userfaultfd descriptor.
        int fd;

        /// Non-zero while the service thread should continue polling.
        std::atomic<std::uint32_t> running;

        /// Byte size used for wake alignment.
        std::size_t pageBytes;

        /// Service thread that handles page-fault messages.
        std::thread thread;
    };

    /// Returns a page-aligned address not greater than the given address.
    unsigned long alignFaultAddress(const unsigned long address, const std::size_t pageBytes) noexcept
    {
        const unsigned long mask = static_cast<unsigned long>(pageBytes - 1U);
        return address & ~mask;
    }

    /// Wakes a faulting address after the registry resolver mapped the segment.
    void wakeFaultAddress(const int fd, const unsigned long address, const std::size_t pageBytes) noexcept
    {
        struct uffdio_range range
        {
        };
        range.start = alignFaultAddress(address, pageBytes);
        range.len = static_cast<unsigned long>(pageBytes);
        static_cast<void>(::ioctl(fd, UFFDIO_WAKE, &range));
    }

    /// Terminates the process when a userfaultfd page fault cannot be resolved.
    [[noreturn]] void abortUnresolvedUserFault() noexcept
    {
        std::abort();
    }

    /// Handles one userfaultfd page-fault message.
    void handleUserFaultMessage(UserFaultState& state, const struct uffd_msg& message) noexcept
    {
        if (message.event != UFFD_EVENT_PAGEFAULT)
        {
            return;
        }
        const unsigned long address = static_cast<unsigned long>(message.arg.pagefault.address);
        void* const faultAddress = mpcabi::detail::pointerFromAddress<void>(static_cast<std::uintptr_t>(address));
        const mpcabi::heap::FaultAddressResolution resolution = mpcabi::heap::resolveFaultAddress(faultAddress);
        if ((resolution == mpcabi::heap::FaultAddressResolution::MappedCommittedRange) ||
            (resolution == mpcabi::heap::FaultAddressResolution::AlreadyMappedCommittedRange))
        {
            wakeFaultAddress(state.fd, address, state.pageBytes);
            return;
        }
        abortUnresolvedUserFault();
    }

    /// Polls userfaultfd and maps committed shared-heap segments on demand.
    void userFaultThread(UserFaultState* const state) noexcept
    {
        if (state == nullptr)
        {
            return;
        }
        while (state->running.load(std::memory_order_acquire) != 0U)
        {
            struct pollfd pollEntry
            {
            };
            pollEntry.fd = state->fd;
            pollEntry.events = static_cast<short>(POLLIN);
            const int pollResult = ::poll(&pollEntry, 1U, PollTimeoutMilliseconds);
            if (pollResult <= 0)
            {
                continue;
            }
            struct uffd_msg message
            {
            };
            const ssize_t bytes = ::read(state->fd, &message, sizeof(message));
            if (bytes == static_cast<ssize_t>(sizeof(message)))
            {
                handleUserFaultMessage(*state, message);
            }
        }
    }

    /// Stops and releases a userfaultfd service state.
    void destroyUserFaultState(UserFaultState* const state) noexcept
    {
        if (state == nullptr)
        {
            return;
        }
        state->running.store(0U, std::memory_order_release);
        if (state->thread.joinable())
        {
            state->thread.join();
        }
        if (state->fd >= 0)
        {
            static_cast<void>(::close(state->fd));
            state->fd = InvalidFileDescriptor;
        }
        delete state;
    }

    /// Starts a userfaultfd service for all heap windows known at guard creation time.
    UserFaultState* createUserFaultState() noexcept
    {
        const int fd = createUserfaultFd();
        if (fd < 0)
        {
            return nullptr;
        }

        std::array<mpcabi::heap::FaultMappedHeapWindow, MaxRegisteredWindows> windows{};
        const std::size_t count = mpcabi::heap::snapshotFaultMappedHeapWindows(windows.data(), windows.size());
        if (count == 0U)
        {
            static_cast<void>(::close(fd));
            return nullptr;
        }
        for (std::size_t index = 0U; index < count; ++index)
        {
            if (registerWindow(fd, windows[index]) == WindowRegistrationResult::Failed)
            {
                static_cast<void>(::close(fd));
                return nullptr;
            }
        }

        auto* const state =
            new (std::nothrow) UserFaultState{fd, std::atomic<std::uint32_t>{1U}, hostPageSize(), std::thread{}};
        if (state == nullptr)
        {
            static_cast<void>(::close(fd));
            return nullptr;
        }
        try
        {
            state->thread = std::thread{&userFaultThread, state};
        }
        catch (...)
        {
            destroyUserFaultState(state);
            return nullptr;
        }
        return state;
    }
} // namespace

namespace mpcabi::heap
{

    /// \brief Implements configuredFaultMappingBackend.
    FaultMappingBackend configuredFaultMappingBackend() noexcept
    {
        return FaultMappingBackend::LinuxUserfaultfd;
    }

    /// \brief Implements faultMappingBackendAvailable.
    bool faultMappingBackendAvailable() noexcept
    {
        const int fd = createUserfaultFd();
        if (fd < 0)
        {
            return false;
        }
        static_cast<void>(::close(fd));
        return true;
    }

    /// \brief Implements FaultMappingGuard::FaultMappingGuard.
    FaultMappingGuard::FaultMappingGuard() noexcept : token_{createUserFaultState()}
    {
    }

    /// \brief Implements FaultMappingGuard::FaultMappingGuard.
    FaultMappingGuard::~FaultMappingGuard() noexcept
    {
        destroyUserFaultState(static_cast<UserFaultState*>(token_));
        token_ = nullptr;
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
            destroyUserFaultState(static_cast<UserFaultState*>(token_));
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
