// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <mpcabi/os/liveness.hpp>

#if !defined(__linux__)
#error "liveness tokens need Linux open file description locks; this POSIX platform is not supported"
#endif

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mpcabi/os/error.hpp>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

// pidfd_open (Linux 5.3) is system call 434 on x86-64; older headers (glibc 2.28) lack the name, and older kernels
// fail the call with ENOSYS.
#if !defined(SYS_pidfd_open)
#define SYS_pidfd_open 434
#endif

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        /// Fills `lock` to cover byte `role` of the file.
        struct flock byteLock(const short type, const std::uint32_t role) noexcept
        {
            struct flock lock
            {
            };
            lock.l_type = type;
            lock.l_whence = SEEK_SET;
            lock.l_start = static_cast<off_t>(role);
            lock.l_len = 1;
            lock.l_pid = 0;
            return lock;
        }

        /// Descriptor kept by `object`, or throws.
        int keptDescriptor(const SharedMemory& object)
        {
            const std::intptr_t descriptor = object.nativeDescriptor();
            if (descriptor < 0)
            {
                throw Error{"liveness needs a shared object opened with SharedMemoryOptions::keepDescriptor"};
            }
            return static_cast<int>(descriptor);
        }

        /// Duplicates the descriptor kept by `object` (close-on-exec), or throws. The duplicate shares the open file
        /// description that the object is mapped through: good for probing locks, not for holding one.
        int duplicateDescriptor(const SharedMemory& object)
        {
            const int duplicate = ::fcntl(keptDescriptor(object), F_DUPFD_CLOEXEC, 0);
            if (duplicate < 0)
            {
                throwSystemError("fcntl F_DUPFD_CLOEXEC");
            }
            return duplicate;
        }

        bool refersTo(const int descriptor, const struct stat& file) noexcept
        {
            struct stat status
            {
            };
            return (::fstat(descriptor, &status) == 0) && (status.st_dev == file.st_dev) &&
                   (status.st_ino == file.st_ino);
        }

        /// Opens a new open file description of `object` (read-write, close-on-exec), or throws. Only copies of the
        /// returned descriptor reference it: the object's mappings and its kept descriptor, which a forked child
        /// inherits, use another one.
        int openOwnDescriptor(const SharedMemory& object)
        {
            const int kept = keptDescriptor(object);
            struct stat file
            {
            };
            if (::fstat(kept, &file) != 0)
            {
                throwSystemError("fstat liveness object");
            }
            std::array<char, 64U> path{};
            static_cast<void>(std::snprintf(path.data(), path.size(), "/proc/self/fd/%d", kept));
            int descriptor = ::open(path.data(), O_RDWR | O_CLOEXEC);
            if ((descriptor >= 0) && refersTo(descriptor, file))
            {
                return descriptor;
            }
            if (descriptor >= 0)
            {
                static_cast<void>(::close(descriptor));
            }
            // Without /proc, open the object by name; the inode check refuses another object that took the name.
            const std::string name = std::string{"/"} + object.name();
            descriptor = ::shm_open(name.c_str(), O_RDWR, static_cast<mode_t>(0));
            if (descriptor < 0)
            {
                throwSystemError("reopening the object for a liveness token (/proc/self/fd, then shm_open)");
            }
            if (!refersTo(descriptor, file))
            {
                static_cast<void>(::close(descriptor));
                throw Error{"liveness token cannot reopen the object: its name now refers to another object"};
            }
            return descriptor;
        }

        /// Reads field 22 (starttime) of /proc/<pid>/stat; 0 when unreadable.
        std::uint64_t processStartTime(const char* const statPath) noexcept
        {
            const int file = ::open(statPath, O_RDONLY | O_CLOEXEC);
            if (file < 0)
            {
                return 0U;
            }
            std::array<char, 1024U> buffer{};
            const ssize_t length = ::read(file, buffer.data(), buffer.size() - 1U);
            static_cast<void>(::close(file));
            if (length <= 0)
            {
                return 0U;
            }
            // The command name (field 2) is parenthesised and may contain spaces; fields 3.. follow the last ')'.
            const char* const nameEnd = std::strrchr(buffer.data(), ')');
            if (nameEnd == nullptr)
            {
                return 0U;
            }
            const char* field = nameEnd + 1;
            for (int index = 3; index <= 22; ++index)
            {
                while (*field == ' ')
                {
                    ++field;
                }
                if (*field == '\0')
                {
                    return 0U;
                }
                if (index == 22)
                {
                    return std::strtoull(field, nullptr, 10);
                }
                while ((*field != ' ') && (*field != '\0'))
                {
                    ++field;
                }
            }
            return 0U;
        }

        /// Inode of a /proc/<pid>/ns/pid link; 0 when unreadable.
        std::uint64_t pidNamespaceInode(const char* const path) noexcept
        {
            struct stat status
            {
            };
            return (::stat(path, &status) == 0) ? static_cast<std::uint64_t>(status.st_ino) : 0U;
        }

        ProcessIdentity identityOf(const pid_t processId) noexcept
        {
            std::array<char, 64U> statPath{};
            std::array<char, 64U> namespacePath{};
            static_cast<void>(std::snprintf(statPath.data(), statPath.size(), "/proc/%d/stat", processId));
            static_cast<void>(std::snprintf(namespacePath.data(), namespacePath.size(), "/proc/%d/ns/pid", processId));
            return ProcessIdentity{static_cast<std::uint64_t>(processId), pidNamespaceInode(namespacePath.data()),
                                   processStartTime(statPath.data())};
        }

        /// pidfd of `peer` when it lives in the caller's pid namespace and its start token still matches; -1
        /// otherwise.
        int openPeerPidDescriptor(const ProcessIdentity& peer) noexcept
        {
            if ((peer.processId == 0U) || (peer.pidNamespace == 0U))
            {
                return -1;
            }
            const ProcessIdentity self = currentProcessIdentity();
            if (self.pidNamespace != peer.pidNamespace)
            {
                return -1;
            }
            const auto processId = static_cast<pid_t>(peer.processId);
            const long descriptor = ::syscall(SYS_pidfd_open, processId, 0);
            if (descriptor < 0)
            {
                return -1;
            }
            // The pidfd pins the process now; a different start time means the id was reused before.
            if ((peer.startToken != 0U) && (identityOf(processId).startToken != peer.startToken))
            {
                static_cast<void>(::close(static_cast<int>(descriptor)));
                return -1;
            }
            return static_cast<int>(descriptor);
        }

        /// Whether the caller is the live process `owner` names. The process id alone is not enough: a descendant in a
        /// nested pid namespace can get the same number. False when /proc did not give the whole identity.
        bool isCurrentProcess(const ProcessIdentity& owner) noexcept
        {
            if ((owner.pidNamespace == 0U) || (owner.startToken == 0U) ||
                (static_cast<std::uint64_t>(::getpid()) != owner.processId))
            {
                return false;
            }
            const ProcessIdentity self = currentProcessIdentity();
            return (self.pidNamespace == owner.pidNamespace) && (self.startToken == owner.startToken);
        }
    } // namespace

    ProcessIdentity currentProcessIdentity() noexcept
    {
        return ProcessIdentity{static_cast<std::uint64_t>(::getpid()), pidNamespaceInode("/proc/self/ns/pid"),
                               processStartTime("/proc/self/stat")};
    }

    LivenessToken::LivenessToken() noexcept : handle_{-1}, owner_{}, role_{0U} {}

    LivenessToken::LivenessToken(const SharedMemory& object, const std::uint32_t role, const ObjectAccess& access)
        : handle_{-1}, owner_{}, role_{role}
    {
        static_cast<void>(access);
        const int descriptor = openOwnDescriptor(object);
        struct flock lock = byteLock(F_WRLCK, role);
        if (::fcntl(descriptor, F_OFD_SETLK, &lock) != 0)
        {
            const int error = errno;
            static_cast<void>(::close(descriptor));
            if ((error == EAGAIN) || (error == EACCES))
            {
                throw Error{"liveness token is held by another owner"};
            }
            errno = error;
            throwSystemError("fcntl F_OFD_SETLK");
        }
        handle_ = descriptor;
        owner_ = currentProcessIdentity();
    }

    LivenessToken::~LivenessToken() noexcept
    {
        release();
    }

    LivenessToken::LivenessToken(LivenessToken&& other) noexcept
        : handle_{other.handle_}, owner_{other.owner_}, role_{other.role_}
    {
        other.handle_ = -1;
    }

    LivenessToken& LivenessToken::operator=(LivenessToken&& other) noexcept
    {
        if (this != &other)
        {
            release();
            handle_ = other.handle_;
            owner_ = other.owner_;
            role_ = other.role_;
            other.handle_ = -1;
        }
        return *this;
    }

    bool LivenessToken::valid() const noexcept
    {
        return handle_ >= 0;
    }

    void LivenessToken::closeInheritedCopy() noexcept
    {
        if (handle_ >= 0)
        {
            static_cast<void>(::close(static_cast<int>(handle_)));
            handle_ = -1;
        }
    }

    void LivenessToken::release() noexcept
    {
        if (handle_ >= 0)
        {
            // A forked child shares the open file description, so its unlock would release the parent's lock. The
            // owner unlocks before closing because forked children may still hold copies of the descriptor.
            if (isCurrentProcess(owner_))
            {
                struct flock lock = byteLock(F_UNLCK, role_);
                static_cast<void>(::fcntl(static_cast<int>(handle_), F_OFD_SETLK, &lock));
            }
            static_cast<void>(::close(static_cast<int>(handle_)));
            handle_ = -1;
        }
    }

    PeerWatch::PeerWatch() noexcept : handle_{-1}, pidDescriptor_{-1}, role_{0U} {}

    PeerWatch::PeerWatch(const SharedMemory& object, const std::uint32_t peerRole, const ProcessIdentity& peer)
        : handle_{-1}, pidDescriptor_{-1}, role_{peerRole}
    {
        handle_ = duplicateDescriptor(object);
        pidDescriptor_ = openPeerPidDescriptor(peer);
    }

    PeerWatch::~PeerWatch() noexcept
    {
        release();
    }

    PeerWatch::PeerWatch(PeerWatch&& other) noexcept
        : handle_{other.handle_}, pidDescriptor_{other.pidDescriptor_}, role_{other.role_}
    {
        other.handle_ = -1;
        other.pidDescriptor_ = -1;
    }

    PeerWatch& PeerWatch::operator=(PeerWatch&& other) noexcept
    {
        if (this != &other)
        {
            release();
            handle_ = other.handle_;
            pidDescriptor_ = other.pidDescriptor_;
            role_ = other.role_;
            other.handle_ = -1;
            other.pidDescriptor_ = -1;
        }
        return *this;
    }

    bool PeerWatch::isAlive() noexcept
    {
        if (handle_ < 0)
        {
            return false;
        }
        if (pidDescriptor_ >= 0)
        {
            struct pollfd exitEvent
            {
            };
            exitEvent.fd = static_cast<int>(pidDescriptor_);
            exitEvent.events = POLLIN;
            if (::poll(&exitEvent, 1U, 0) > 0)
            {
                return false;
            }
        }
        struct flock probe = byteLock(F_WRLCK, role_);
        if (::fcntl(static_cast<int>(handle_), F_OFD_GETLK, &probe) != 0)
        {
            return false;
        }
        return probe.l_type != F_UNLCK;
    }

    int PeerWatch::pidDescriptor() const noexcept
    {
        return static_cast<int>(pidDescriptor_);
    }

    void PeerWatch::release() noexcept
    {
        if (handle_ >= 0)
        {
            static_cast<void>(::close(static_cast<int>(handle_)));
            handle_ = -1;
        }
        if (pidDescriptor_ >= 0)
        {
            static_cast<void>(::close(static_cast<int>(pidDescriptor_)));
            pidDescriptor_ = -1;
        }
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
