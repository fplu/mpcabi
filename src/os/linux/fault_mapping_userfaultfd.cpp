// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Linux userfaultfd fault backend: one userfaultfd descriptor and one service thread per process. A heap window is a
// private reservation, inaccessible until it is registered with the descriptor and read-write from then on; when a
// thread touches a part that holds no segment view, the kernel suspends it and the service thread maps the segment and
// wakes it. A fault that no segment can serve gets an inaccessible page instead, so the woken thread dies of SIGSEGV at
// its faulting instruction. The thread sleeps in poll() without a timeout until a fault arrives or the last reference
// stops it through an eventfd. A range that a segment view gives back is inaccessible until the backend has registered
// it again. The backend does not run under mlockall(MCL_FUTURE), which populates mappings as they are made.

#include "../fault_backend.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/heap/detail/fault_registry.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <mutex>
#include <new>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unistd.h>

namespace
{
    using mpcabi::heap::detail::FaultAddressResolution;
    using mpcabi::heap::detail::FaultBackendMode;

    /// No descriptor.
    constexpr int InvalidFileDescriptor = -1;

    /// Fault messages one read() takes at most.
    constexpr std::size_t MessageBatchCount = 16U;

    std::size_t hostPageSize() noexcept
    {
        const long value = ::sysconf(_SC_PAGESIZE);
        if (value <= 0L)
        {
            return 4096U;
        }
        return static_cast<std::size_t>(value);
    }

    /// True when the page at `address` is resident.
    bool pageIsResident(void* const address, const std::size_t pageBytes) noexcept
    {
        unsigned char residency = 0U;
        return (::mincore(address, pageBytes, &residency) == 0) && ((residency & 1U) != 0U);
    }

    /// Checks that a new private mapping starts without pages, as userfaultfd needs: under mlockall(MCL_FUTURE) every
    /// mapping is populated as it is made, and a populated page never faults. False with `error` set
    /// (LockedFutureMappingsError, or the errno of the probe mapping) otherwise.
    bool newMappingsStartEmpty(int& error) noexcept
    {
        const std::size_t pageBytes = hostPageSize();
        void* const page = ::mmap(nullptr, pageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED)
        {
            error = errno;
            return false;
        }
        const bool resident = pageIsResident(page, pageBytes);
        static_cast<void>(::munmap(page, pageBytes));
        if (resident)
        {
            error = mpcabi::heap::detail::LockedFutureMappingsError;
            return false;
        }
        return true;
    }

#if defined(UFFD_USER_MODE_ONLY)
    constexpr int UserModeOnlyFlag = UFFD_USER_MODE_ONLY;
#else
    /// The Linux 5.11 value, for kernel headers that predate the flag.
    constexpr int UserModeOnlyFlag = 1;
#endif

    /// Creates a configured userfaultfd descriptor and reports its mode. -1 with errno set when the kernel or its
    /// policy refuses it.
    int createUserfaultFd(FaultBackendMode& mode) noexcept
    {
        mode = FaultBackendMode::Userfaultfd;
        long descriptor = ::syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK);
        if ((descriptor < 0L) && (errno == EPERM))
        {
            // With vm.unprivileged_userfaultfd = 0, the default since Linux 5.11, a process without CAP_SYS_PTRACE
            // may still handle the faults of user-mode code. Faults that the kernel takes inside a system call
            // then fail the call with EFAULT instead of reaching the service thread.
            descriptor = ::syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK | UserModeOnlyFlag);
            if ((descriptor < 0L) && (errno == EINVAL))
            {
                // A kernel before 5.11, which lacks the flag: the plain call's refusal is the cause.
                errno = EPERM;
            }
            mode = FaultBackendMode::UserfaultfdUserModeOnly;
        }
        if (descriptor < 0L)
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
            const int error = errno;
            static_cast<void>(::close(fd));
            errno = error;
            return InvalidFileDescriptor;
        }
        return fd;
    }

    /// The running service: its descriptor and the thread that reads it.
    struct UserFaultService final
    {
        int fd;

        /// eventfd that the last reference writes to stop the thread.
        int stopFd;

        /// Bytes of the page that UFFDIO_WAKE wakes.
        std::size_t pageBytes;

        std::thread thread;
    };

    /// Guards gReferences and gService.
    std::mutex gServiceMutex{};
    static_assert(std::is_trivially_destructible<std::mutex>::value,
                  "the service mutex must outlive every static destructor");

    /// Backend references held in this process; the service runs while it is non-zero.
    std::uint32_t gReferences = 0U;

    UserFaultService* gService = nullptr;

    /// Mode of the running service's descriptor, NotRunning without a service.
    std::atomic<FaultBackendMode> gMode{FaultBackendMode::NotRunning};

    /// gService->fd while the service runs. Callers of attach, detach and reattach hold a reference, so it cannot
    /// change under them; the service thread reads it without taking gServiceMutex.
    std::atomic<int> gDescriptor{InvalidFileDescriptor};

    unsigned long alignFaultAddress(const unsigned long address, const std::size_t pageBytes) noexcept
    {
        const unsigned long mask = static_cast<unsigned long>(pageBytes - 1U);
        return address & ~mask;
    }

    /// Wakes the threads suspended on the page of `address`; they then fault again on whatever is mapped there.
    void wakeFaultAddress(const int fd, const unsigned long address, const std::size_t pageBytes) noexcept
    {
        struct uffdio_range range
        {
        };
        range.start = alignFaultAddress(address, pageBytes);
        range.len = static_cast<unsigned long>(pageBytes);
        static_cast<void>(::ioctl(fd, UFFDIO_WAKE, &range));
    }

    void handleUserFaultMessage(const UserFaultService& service, const struct uffd_msg& message) noexcept
    {
        if (message.event != UFFD_EVENT_PAGEFAULT)
        {
            return;
        }
        const unsigned long address = static_cast<unsigned long>(message.arg.pagefault.address);
        void* const faultAddress = mpcabi::detail::pointerFromAddress<void>(static_cast<std::uintptr_t>(address));
        switch (mpcabi::heap::detail::resolveFaultAddress(faultAddress))
        {
        case FaultAddressResolution::Mapped:
        case FaultAddressResolution::AlreadyMapped:
        // A window that ended its registration while the fault waited: the thread faults again on the inaccessible
        // range its heap left behind.
        case FaultAddressResolution::NotInRegisteredHeap:
            wakeFaultAddress(service.fd, address, service.pageBytes);
            return;
        case FaultAddressResolution::NotCommitted:
        case FaultAddressResolution::NotMapped:
        case FaultAddressResolution::Corrupt:
        case FaultAddressResolution::Failed:
            break;
        }
        // Nothing can be mapped there. With an inaccessible page in place, the woken thread faults again with SIGSEGV
        // at its faulting instruction, as on the other backends. Without one it would repeat the fault forever, so
        // the process ends instead.
        if (!mpcabi::heap::detail::blockUnresolvedFault(faultAddress, service.pageBytes))
        {
            std::abort();
        }
        wakeFaultAddress(service.fd, address, service.pageBytes);
    }

    /// Handles every pending message. The descriptor is non-blocking, so read() fails with EAGAIN once none is left.
    void readFaultMessages(const UserFaultService& service) noexcept
    {
        std::array<struct uffd_msg, MessageBatchCount> messages{};
        for (;;)
        {
            const ssize_t bytes = ::read(service.fd, messages.data(), sizeof(messages));
            if (bytes < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                return;
            }
            const std::size_t count = static_cast<std::size_t>(bytes) / sizeof(struct uffd_msg);
            if (count == 0U)
            {
                return;
            }
            for (std::size_t index = 0U; index < count; ++index)
            {
                handleUserFaultMessage(service, messages[index]);
            }
        }
    }

    /// Serves page faults until the last reference writes the eventfd. Sleeps in poll() without a timeout.
    void serviceLoop(UserFaultService* const service) noexcept
    {
        std::array<struct pollfd, 2U> entries{};
        entries[0].fd = service->fd;
        entries[0].events = static_cast<short>(POLLIN);
        entries[1].fd = service->stopFd;
        entries[1].events = static_cast<short>(POLLIN);
        for (;;)
        {
            entries[0].revents = 0;
            entries[1].revents = 0;
            if (::poll(entries.data(), static_cast<nfds_t>(entries.size()), -1) < 0)
            {
                // EINTR cannot happen with every signal blocked; ENOMEM passes.
                continue;
            }
            if ((entries[0].revents & POLLIN) != 0)
            {
                readFaultMessages(*service);
            }
            if (entries[1].revents != 0)
            {
                // The last reference ended: every window was detached, which woke its waiting faults.
                return;
            }
        }
    }

    /// Stops the thread, closes the descriptors and frees the service.
    void stopService(UserFaultService* const service) noexcept
    {
        if (service->thread.joinable())
        {
            const std::uint64_t stop = 1U;
            // Only this call writes the counter, once, so the write never finds it full.
            while ((::write(service->stopFd, &stop, sizeof(stop)) < 0) && (errno == EINTR))
            {
            }
            service->thread.join();
        }
        static_cast<void>(::close(service->stopFd));
        static_cast<void>(::close(service->fd));
        delete service;
    }

    /// Creates the descriptors and starts the service thread. Null with `error` set on failure.
    UserFaultService* startService(FaultBackendMode& mode, int& error) noexcept
    {
        const int fd = createUserfaultFd(mode);
        if (fd < 0)
        {
            error = errno;
            return nullptr;
        }
        const int stopFd = ::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK);
        if (stopFd < 0)
        {
            error = errno;
            static_cast<void>(::close(fd));
            return nullptr;
        }
        auto* const service = new (std::nothrow) UserFaultService{fd, stopFd, hostPageSize(), std::thread{}};
        if (service == nullptr)
        {
            static_cast<void>(::close(stopFd));
            static_cast<void>(::close(fd));
            error = ENOMEM;
            return nullptr;
        }
        // The thread inherits this mask. With every signal blocked no handler ever runs on it, so none can touch heap
        // memory that only this thread could map.
        sigset_t blocked;
        static_cast<void>(::sigfillset(&blocked));
        sigset_t previous;
        const bool masked = ::pthread_sigmask(SIG_SETMASK, &blocked, &previous) == 0;
        try
        {
            service->thread = std::thread{&serviceLoop, service};
        }
        catch (const std::system_error& failure)
        {
            error = failure.code().value();
        }
        catch (...)
        {
            error = ENOMEM;
        }
        if (masked)
        {
            static_cast<void>(::pthread_sigmask(SIG_SETMASK, &previous, nullptr));
        }
        if (!service->thread.joinable())
        {
            stopService(service);
            return nullptr;
        }
        return service;
    }

    /// Registers [address, address + bytes) for missing-page faults. 0, or the errno of UFFDIO_REGISTER.
    int registerRange(const int fd, void* const address, const std::size_t bytes) noexcept
    {
        struct uffdio_register registration
        {
        };
        registration.range.start = static_cast<unsigned long>(mpcabi::detail::addressFromPointer(address));
        registration.range.len = static_cast<unsigned long>(bytes);
        registration.mode = UFFDIO_REGISTER_MODE_MISSING;
        return (::ioctl(fd, UFFDIO_REGISTER, &registration) == 0) ? 0 : errno;
    }
} // namespace

namespace mpcabi::heap
{
    MPCABI_BEGIN_NAMESPACE

    FaultMappingBackend configuredFaultMappingBackend() noexcept
    {
        return FaultMappingBackend::LinuxUserfaultfd;
    }

    bool faultMappingBackendAvailable() noexcept
    {
        int error = 0;
        if (!newMappingsStartEmpty(error))
        {
            return false;
        }
        detail::FaultBackendMode mode = detail::FaultBackendMode::NotRunning;
        const int fd = createUserfaultFd(mode);
        if (fd < 0)
        {
            return false;
        }
        static_cast<void>(::close(fd));
        return true;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap

namespace mpcabi::heap::detail
{
    MPCABI_BEGIN_NAMESPACE

    const char* faultBackendName() noexcept
    {
        return "userfaultfd";
    }

    FaultBackendMode activeFaultBackendMode() noexcept
    {
        return gMode.load(std::memory_order_acquire);
    }

    bool acquireFaultBackend(int& error) noexcept
    {
        error = 0;
        // On every reference, since each heap reserves its window after taking one: mlockall(MCL_FUTURE) may have
        // been called since the service started.
        if (!newMappingsStartEmpty(error))
        {
            return false;
        }
        const std::lock_guard<std::mutex> lock{gServiceMutex};
        if (gReferences == 0U)
        {
            FaultBackendMode mode = FaultBackendMode::NotRunning;
            gService = startService(mode, error);
            if (gService == nullptr)
            {
                return false;
            }
            gDescriptor.store(gService->fd, std::memory_order_release);
            gMode.store(mode, std::memory_order_release);
        }
        ++gReferences;
        return true;
    }

    void releaseFaultBackend() noexcept
    {
        const std::lock_guard<std::mutex> lock{gServiceMutex};
        if (gReferences == 0U)
        {
            return;
        }
        --gReferences;
        if (gReferences == 0U)
        {
            gMode.store(FaultBackendMode::NotRunning, std::memory_order_release);
            gDescriptor.store(InvalidFileDescriptor, std::memory_order_release);
            stopService(gService);
            gService = nullptr;
        }
    }

    bool attachFaultWindow(void* const base, const std::size_t bytes, int& error) noexcept
    {
        const int fd = gDescriptor.load(std::memory_order_acquire);
        if (fd < 0)
        {
            error = EBADF;
            return false;
        }
        // UFFDIO_REGISTER needs VM_MAYWRITE, which a private mapping has whatever its protection, but userfaultfd
        // sees only the faults that the protection allows: registered while inaccessible, then read-write.
        error = registerRange(fd, base, bytes);
        if ((error == 0) && (::mprotect(base, bytes, PROT_READ | PROT_WRITE) != 0))
        {
            error = errno;
            detachFaultWindow(base, bytes);
        }
        return error == 0;
    }

    void detachFaultWindow(void* const base, const std::size_t bytes) noexcept
    {
        const int fd = gDescriptor.load(std::memory_order_acquire);
        // Inaccessible first: a thread that touches the window after the unregister faults with SIGSEGV instead of
        // getting a private zero page, and so does a thread the unregister wakes from a suspended fault.
        static_cast<void>(::mprotect(base, bytes, PROT_NONE));
        if (fd < 0)
        {
            return;
        }
        struct uffdio_range range
        {
        };
        range.start = static_cast<unsigned long>(mpcabi::detail::addressFromPointer(base));
        range.len = static_cast<unsigned long>(bytes);
        static_cast<void>(::ioctl(fd, UFFDIO_UNREGISTER, &range));
    }

    bool reattachFaultRange(void* const address, const std::size_t bytes) noexcept
    {
        const int fd = gDescriptor.load(std::memory_order_acquire);
        // The range came back inaccessible and becomes read-write only once registered, so no touch in between can
        // populate a private zero page that the fault path would never see. When a step fails, it stays inaccessible
        // and a touch faults instead of reading zeros.
        if ((fd < 0) || (registerRange(fd, address, bytes) != 0) ||
            (::mprotect(address, bytes, PROT_READ | PROT_WRITE) != 0))
        {
            return false;
        }
        // A populated page never faults, so it would serve private zeros: the work of mlockall(MCL_FUTURE) called after
        // the backend started. Such a range faults with SIGSEGV instead.
        if (pageIsResident(address, hostPageSize()))
        {
            static_cast<void>(::mprotect(address, bytes, PROT_NONE));
            return false;
        }
        return true;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap::detail
