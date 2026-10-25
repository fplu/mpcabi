// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "../error_platform.hpp"
#include "../shared_memory_platform.hpp"
#include "../virtual_memory_platform.hpp"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <mpcabi/detail/static_string.hpp>
#include <mpcabi/os/detail/publication.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        /// POSIX shared-memory name: '/' followed by the object name.
        using NativeName = mpcabi::detail::StaticString<MaxSharedObjectNameBytes + 1U>;

        /// Where shm_open keeps its objects (glibc and musl on Linux). Atomic publication links new objects into it
        /// under the name that shm_open looks up.
        constexpr const char* SharedMemoryDirectory = "/dev/shm";

        /// "/dev/shm/" followed by an object name.
        using ObjectPath = mpcabi::detail::StaticString<sizeof("/dev/shm/") + MaxSharedObjectNameBytes>;

        /// "/proc/self/fd/" followed by a descriptor number.
        using DescriptorPath = mpcabi::detail::StaticString<sizeof("/proc/self/fd/") + 16U>;

        /// CreateOrOpen gives up when an object that held the name disappeared before it could be opened this many
        /// times.
        constexpr int MaxCreateOrOpenAttempts = 3;

        /// Protection of a range that a closed or failed view gives back to its window, with both fault backends.
        /// userfaultfd serves a read-write range only while it is registered, and a fresh reservation is not: a touch
        /// before the backend registers it again would get a private zero page in place of the segment, and keep it.
        /// The backend makes the range read-write once it has registered it (reattachFaultRange).
        constexpr int GivenBackProtection = PROT_NONE;

        /// Publication of new objects as the first creation found it. NonAtomic is final, so later creations skip the
        /// O_TMPFILE attempt.
        constexpr int PublicationUnknown = 0;
        constexpr int PublicationAtomic = 1;
        constexpr int PublicationNonAtomic = 2;
        std::atomic<int> gDetectedPublication{PublicationUnknown};

        /// Set by detail::setPublicationModeForTest(NonAtomic).
        std::atomic<bool> gNonAtomicPublicationForced{false};

        /// Builds the POSIX name of a valid object name. Returns false instead of cutting a name that does not fit.
        bool tryNativeName(const char* const name, NativeName& result) noexcept
        {
            result.clear();
            result.appendChar('/');
            result.append(name);
            return !result.truncated();
        }

        NativeName nativeName(const char* const name)
        {
            NativeName result{};
            if (!tryNativeName(name, result))
            {
                throw Error{"shared memory name is too long", ErrorKind::InvalidName};
            }
            return result;
        }

        bool tryObjectPath(const char* const name, ObjectPath& result) noexcept
        {
            result.clear();
            result.append(SharedMemoryDirectory);
            result.appendChar('/');
            result.append(name);
            return !result.truncated();
        }

        DescriptorPath descriptorPath(const int fileDescriptor) noexcept
        {
            DescriptorPath result{};
            result.append("/proc/self/fd/");
            result.appendUnsigned(static_cast<std::uint64_t>(fileDescriptor));
            return result;
        }

        /// Closes a descriptor without disturbing errno.
        void closeQuietly(const int fileDescriptor) noexcept
        {
            const int savedErrno = errno;
            static_cast<void>(::close(fileDescriptor));
            errno = savedErrno;
        }

        [[noreturn]] void throwObjectExists()
        {
            throw Error{"shared memory object already exists", ErrorKind::AlreadyExists, EEXIST};
        }

        /// Sets the exact permission bits, the size and, when requested, the backing pages of a new object. Throws;
        /// the caller discards the object.
        void prepareCreatedObject(const int fileDescriptor, const std::size_t size, const SharedMemoryOptions& options)
        {
            if (::fchmod(fileDescriptor, static_cast<mode_t>(options.access.posixMode & 07777U)) != 0)
            {
                throwSystemError("fchmod shared memory");
            }
            if (::ftruncate(fileDescriptor, static_cast<off_t>(size)) != 0)
            {
                throwSystemError("ftruncate shared memory");
            }
            if (!options.preallocate)
            {
                return;
            }
            int result = 0;
            do
            {
                result = ::posix_fallocate(fileDescriptor, 0, static_cast<off_t>(size));
            } while (result == EINTR);
            if (result == ENOSPC)
            {
                throw Error{"shared memory creation failed: no space left for the object (is /dev/shm full?)",
                            ErrorKind::Exhausted, ENOSPC};
            }
            // A filesystem without allocation support keeps the sparse object created by ftruncate.
            if ((result != 0) && (result != EINVAL) && (result != EOPNOTSUPP) && (result != ENODEV))
            {
                throwSystemError("posix_fallocate shared memory", result, classifySystemError(result));
            }
        }

        std::size_t objectSize(const int fileDescriptor)
        {
            struct stat status
            {
            };
            if (::fstat(fileDescriptor, &status) != 0)
            {
                throwSystemError("fstat shared memory");
            }
            return (status.st_size < 0) ? 0U : static_cast<std::size_t>(status.st_size);
        }

        /// Maps a descriptor anywhere, or over the reserved range [requestedAddress, requestedAddress + size) of a
        /// VirtualAddressWindow: MAP_FIXED replaces that part of the reservation in one call. A failed MAP_FIXED may
        /// already have removed the reservation, so the range is reserved again, inaccessible, before the error is
        /// thrown.
        void* mapDescriptor(const int fileDescriptor, const std::size_t size, void* const requestedAddress)
        {
            if (requestedAddress == nullptr)
            {
                void* const data = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fileDescriptor, 0);
                if (data == MAP_FAILED)
                {
                    throwSystemError("mmap");
                }
                return data;
            }
            void* const data =
                ::mmap(requestedAddress, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fileDescriptor, 0);
            if (data == MAP_FAILED)
            {
                const int error = errno;
                static_cast<void>(restoreReservation(requestedAddress, size, GivenBackProtection));
                throwSystemError("mmap fixed replace", error, classifySystemError(error));
            }
            return data;
        }

        /// Unmaps a view. A view over a window's range (`reserved`) leaves a fresh inaccessible reservation behind, so
        /// the window still owns the range; only when that mmap fails is the range unmapped.
        void unmapView(void* const data, const std::size_t size, const bool reserved) noexcept
        {
            if (reserved && restoreReservation(data, size, GivenBackProtection))
            {
                return;
            }
            static_cast<void>(::munmap(data, size));
        }

        /// True when /proc/self/fd/<fileDescriptor> names that open file, so linkat can give it a name.
        bool procNamesDescriptor(const int fileDescriptor) noexcept
        {
            const DescriptorPath path = descriptorPath(fileDescriptor);
            struct stat named
            {
            };
            struct stat opened
            {
            };
            return (::fstatat(AT_FDCWD, path.c_str(), &named, 0) == 0) && (::fstat(fileDescriptor, &opened) == 0) &&
                   (named.st_dev == opened.st_dev) && (named.st_ino == opened.st_ino);
        }

        /// Opens an unnamed object in SharedMemoryDirectory that /proc names. Returns -1 with `error` 0 when this
        /// system cannot (a kernel or a filesystem without O_TMPFILE, no /dev/shm, no /proc), or -1 with the errno of
        /// another failure.
        int openUnnamedObject(int& error) noexcept
        {
            error = 0;
#if defined(O_TMPFILE)
            const int fileDescriptor =
                ::open(SharedMemoryDirectory, O_TMPFILE | O_RDWR | O_CLOEXEC, static_cast<mode_t>(0600));
            if (fileDescriptor < 0)
            {
                const int openError = errno;
                // EISDIR: a kernel that predates O_TMPFILE; EOPNOTSUPP: a filesystem without it.
                if ((openError != EISDIR) && (openError != EOPNOTSUPP) && (openError != ENOENT) &&
                    (openError != EINVAL))
                {
                    error = openError;
                }
                return -1;
            }
            if (!procNamesDescriptor(fileDescriptor))
            {
                closeQuietly(fileDescriptor);
                return -1;
            }
            return fileDescriptor;
#else
            return -1;
#endif
        }

        /// Records what the first creation found; a concurrent creation may have recorded it already.
        void recordPublication(const int detected) noexcept
        {
            int expected = PublicationUnknown;
            static_cast<void>(gDetectedPublication.compare_exchange_strong(
                expected, detected, std::memory_order_acq_rel, std::memory_order_acquire));
        }

        /// A new object: its descriptor and its mapping. The descriptor is -1 when another object holds the name.
        struct CreatedObject final
        {
            int fileDescriptor;
            void* data;
        };

        /// Builds the object unnamed (mode, size, pages, mapping, initializer), then links it into /dev/shm under its
        /// name, so openers find it only once it is complete. Discards it when the name is taken: before it is built
        /// when the name exists already, at the link when another process took it meanwhile.
        CreatedObject publishUnnamedObject(const int fileDescriptor, const char* const name, const std::size_t size,
                                           void* const requestedAddress, const SharedMemoryOptions& options,
                                           const detail::InitializeObject initialize, void* const context)
        {
            ObjectPath path{};
            void* data = nullptr;
            try
            {
                if (!tryObjectPath(name, path))
                {
                    throw Error{"shared memory name is too long", ErrorKind::InvalidName};
                }
                struct stat existing
                {
                };
                if (::fstatat(AT_FDCWD, path.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0)
                {
                    closeQuietly(fileDescriptor);
                    return CreatedObject{-1, nullptr};
                }
                prepareCreatedObject(fileDescriptor, size, options);
                data = mapDescriptor(fileDescriptor, size, requestedAddress);
                if (initialize != nullptr)
                {
                    initialize(data, size, context);
                }
            }
            catch (...)
            {
                if (data != nullptr)
                {
                    unmapView(data, size, requestedAddress != nullptr);
                }
                closeQuietly(fileDescriptor);
                throw;
            }
            // linkat(AT_EMPTY_PATH) would not need /proc, but before Linux 6.10 it needs CAP_DAC_READ_SEARCH.
            const DescriptorPath source = descriptorPath(fileDescriptor);
            if (::linkat(AT_FDCWD, source.c_str(), AT_FDCWD, path.c_str(), AT_SYMLINK_FOLLOW) != 0)
            {
                const int error = errno;
                unmapView(data, size, requestedAddress != nullptr);
                closeQuietly(fileDescriptor);
                if (error == EEXIST)
                {
                    return CreatedObject{-1, nullptr};
                }
                throwSystemError("linkat shared memory", error, classifySystemError(error));
            }
            return CreatedObject{fileDescriptor, data};
        }

        /// Creates the object by name and builds it in place, so openers may find it before its mode, size and
        /// contents are final. Returns descriptor -1 when the name is taken.
        CreatedObject createNamedObject(const NativeName& native, const std::size_t size, void* const requestedAddress,
                                        const SharedMemoryOptions& options, const detail::InitializeObject initialize,
                                        void* const context)
        {
            const int fileDescriptor = ::shm_open(native.c_str(), O_RDWR | O_CREAT | O_EXCL, static_cast<mode_t>(0600));
            if (fileDescriptor < 0)
            {
                if (errno == EEXIST)
                {
                    return CreatedObject{-1, nullptr};
                }
                throwSystemError("shm_open create");
            }
            void* data = nullptr;
            try
            {
                prepareCreatedObject(fileDescriptor, size, options);
                data = mapDescriptor(fileDescriptor, size, requestedAddress);
                if (initialize != nullptr)
                {
                    initialize(data, size, context);
                }
            }
            catch (...)
            {
                if (data != nullptr)
                {
                    unmapView(data, size, requestedAddress != nullptr);
                }
                closeQuietly(fileDescriptor);
                static_cast<void>(::shm_unlink(native.c_str()));
                throw;
            }
            return CreatedObject{fileDescriptor, data};
        }

        /// Creates the object atomically when this system allows it, by name otherwise.
        CreatedObject createObject(const NativeName& native, const char* const name, const std::size_t size,
                                   void* const requestedAddress, const SharedMemoryOptions& options,
                                   const detail::InitializeObject initialize, void* const context)
        {
            if ((!gNonAtomicPublicationForced.load(std::memory_order_acquire)) &&
                (gDetectedPublication.load(std::memory_order_acquire) != PublicationNonAtomic))
            {
                int error = 0;
                const int fileDescriptor = openUnnamedObject(error);
                if (fileDescriptor >= 0)
                {
                    recordPublication(PublicationAtomic);
                    return publishUnnamedObject(fileDescriptor, name, size, requestedAddress, options, initialize,
                                                context);
                }
                if (error != 0)
                {
                    throwSystemError("open /dev/shm O_TMPFILE", error, classifySystemError(error));
                }
                recordPublication(PublicationNonAtomic);
            }
            return createNamedObject(native, size, requestedAddress, options, initialize, context);
        }

        /// Wraps a mapped object, keeping its descriptor only for options.keepDescriptor.
        SharedMemory wrapObject(const char* const name, const SharedMemoryOptions& options, const int fileDescriptor,
                                void* const data, const std::size_t size, const bool fixed, const bool created) noexcept
        {
            std::intptr_t keptDescriptor = -1;
            if (options.keepDescriptor)
            {
                keptDescriptor = static_cast<std::intptr_t>(fileDescriptor);
            }
            else
            {
                closeQuietly(fileDescriptor);
            }
            SharedMemory memory{};
            SharedMemoryAccess::initialize(memory, name, options.access.objectNamespace, size, keptDescriptor, nullptr,
                                           data, fixed, created);
            return memory;
        }

        /// Maps an object opened by name: all of it, or exactly `size` bytes at a fixed `requestedAddress`.
        SharedMemory mapOpenedObject(const int fileDescriptor, const char* const name, const std::size_t size,
                                     void* const requestedAddress, const SharedMemoryOptions& options)
        {
            std::size_t mappedSize = size;
            void* data = nullptr;
            try
            {
                const std::size_t existingSize = objectSize(fileDescriptor);
                if ((existingSize == 0U) || (existingSize < size))
                {
                    throw Error{"shared memory object is smaller than expected", ErrorKind::SizeMismatch};
                }
                mappedSize = (requestedAddress == nullptr) ? existingSize : size;
                data = mapDescriptor(fileDescriptor, mappedSize, requestedAddress);
            }
            catch (...)
            {
                closeQuietly(fileDescriptor);
                throw;
            }
            return wrapObject(name, options, fileDescriptor, data, mappedSize, requestedAddress != nullptr, false);
        }
    } // namespace

    SharedMemory makePlatformSharedMemory(const char* const name, const std::size_t size, void* const requestedAddress,
                                          const SharedMemoryOpenMode mode, const SharedMemoryOptions& options,
                                          const detail::InitializeObject initialize, void* const context)
    {
        validateSharedMemoryArguments(name, size,
                                      (mode != SharedMemoryOpenMode::OpenExisting) || (requestedAddress != nullptr));
        const NativeName native = nativeName(name);
        for (int attempt = 1;; ++attempt)
        {
            if (mode != SharedMemoryOpenMode::CreateNew)
            {
                const int fileDescriptor = ::shm_open(native.c_str(), O_RDWR, static_cast<mode_t>(0));
                if (fileDescriptor >= 0)
                {
                    return mapOpenedObject(fileDescriptor, name, size, requestedAddress, options);
                }
                if ((mode == SharedMemoryOpenMode::OpenExisting) || (errno != ENOENT) ||
                    (attempt > MaxCreateOrOpenAttempts))
                {
                    throwSystemError("shm_open open");
                }
            }
            const CreatedObject created =
                createObject(native, name, size, requestedAddress, options, initialize, context);
            if (created.fileDescriptor >= 0)
            {
                return wrapObject(name, options, created.fileDescriptor, created.data, size,
                                  requestedAddress != nullptr, true);
            }
            if (mode == SharedMemoryOpenMode::CreateNew)
            {
                throwObjectExists();
            }
            // CreateOrOpen: another process published the name since the open above; open its object.
        }
    }

    bool platformAtomicPublicationAvailable() noexcept
    {
        if (gNonAtomicPublicationForced.load(std::memory_order_acquire))
        {
            return false;
        }
        if (gDetectedPublication.load(std::memory_order_acquire) == PublicationUnknown)
        {
            int error = 0;
            const int fileDescriptor = openUnnamedObject(error);
            if (fileDescriptor >= 0)
            {
                // Never linked, so closing frees it.
                closeQuietly(fileDescriptor);
                recordPublication(PublicationAtomic);
            }
            else if (error == 0)
            {
                recordPublication(PublicationNonAtomic);
            }
        }
        return gDetectedPublication.load(std::memory_order_acquire) == PublicationAtomic;
    }

    void platformSetPublicationModeForTest(const detail::PublicationMode mode) noexcept
    {
        gNonAtomicPublicationForced.store(mode == detail::PublicationMode::NonAtomic, std::memory_order_release);
    }

    void SharedMemory::close() noexcept
    {
        if (data_ != nullptr)
        {
            unmapView(data_, size_, placeholderView_);
            data_ = nullptr;
        }
        if (descriptor_ >= 0)
        {
            static_cast<void>(::close(static_cast<int>(descriptor_)));
            descriptor_ = -1;
        }
        if (unlinkOnClose_)
        {
            unlinkName();
        }
        placeholderView_ = false;
        size_ = 0U;
        mappingHandle_ = nullptr;
    }

    void SharedMemory::unlinkName() noexcept
    {
        NativeName native{};
        if ((name_[0] != '\0') && tryNativeName(name_.data(), native))
        {
            static_cast<void>(::shm_unlink(native.c_str()));
        }
        unlinkOnClose_ = false;
    }

    RawSharedMemoryMapping SharedMemory::release() noexcept
    {
        const RawSharedMemoryMapping mapping{data_, size_, nullptr, 0, placeholderView_};
        if (descriptor_ >= 0)
        {
            closeQuietly(static_cast<int>(descriptor_));
        }
        SharedMemoryAccess::resetMovedFrom(*this);
        return mapping;
    }

    RawSharedMemoryMapping mapSharedMemoryAtNoThrow(const char* const name, const ObjectNamespace objectNamespace,
                                                    const std::size_t size, void* const requestedAddress) noexcept
    {
        static_cast<void>(objectNamespace);
        RawSharedMemoryMapping mapping{nullptr, 0U, nullptr, 0, false};
        ObjectPath path{};
        if ((size == 0U) || (requestedAddress == nullptr) || (!isValidSharedObjectName(name)))
        {
            mapping.error = EINVAL;
            return mapping;
        }
        if (!tryObjectPath(name, path))
        {
            mapping.error = ENAMETOOLONG;
            return mapping;
        }
        // The object shm_open would open, without shm_open's name building.
        const int fileDescriptor = ::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fileDescriptor < 0)
        {
            mapping.error = errno;
            return mapping;
        }
        struct stat status
        {
        };
        if (::fstat(fileDescriptor, &status) != 0)
        {
            mapping.error = errno;
            static_cast<void>(::close(fileDescriptor));
            return mapping;
        }
        if ((status.st_size < 0) || (static_cast<std::size_t>(status.st_size) < size))
        {
            mapping.error = EINVAL;
            static_cast<void>(::close(fileDescriptor));
            return mapping;
        }
        void* const data =
            ::mmap(requestedAddress, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fileDescriptor, 0);
        if (data == MAP_FAILED)
        {
            mapping.error = errno;
            // A failed MAP_FIXED may already have removed the reservation.
            static_cast<void>(restoreReservation(requestedAddress, size, GivenBackProtection));
            static_cast<void>(::close(fileDescriptor));
            return mapping;
        }
        static_cast<void>(::close(fileDescriptor));
        mapping.data = data;
        mapping.size = size;
        mapping.reservedView = true;
        return mapping;
    }

    void unmapViewNoThrow(RawSharedMemoryMapping& mapping, const RangeAfterUnmap after) noexcept
    {
        // Both leave an inaccessible reservation; after Reserve, the fault backend makes the range accessible again.
        static_cast<void>(after);
        if (mapping.data != nullptr)
        {
            unmapView(mapping.data, mapping.size, mapping.reservedView);
        }
        mapping.data = nullptr;
        mapping.size = 0U;
        mapping.error = 0;
        mapping.reservedView = false;
    }

    void unmapSharedMemoryNoThrow(RawSharedMemoryMapping& mapping, const RangeAfterUnmap after) noexcept
    {
        unmapViewNoThrow(mapping, after);
        mapping.mappingHandle = nullptr;
    }

    bool unlinkSharedMemory(const char* const name) noexcept
    {
        NativeName native{};
        return isValidSharedObjectName(name) && tryNativeName(name, native) && (::shm_unlink(native.c_str()) == 0);
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
