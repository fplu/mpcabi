// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "kernel_object.hpp"

#include <cstdint>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/liveness.hpp>
#include <string>
#include <windows.h>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        HANDLE asHandle(const std::intptr_t handle) noexcept
        {
            return reinterpret_cast<HANDLE>(handle); // NOLINT(performance-no-int-to-ptr): a HANDLE, never dereferenced
        }

        std::intptr_t asInteger(HANDLE const handle) noexcept
        {
            return reinterpret_cast<std::intptr_t>(handle);
        }

        std::string livenessMutexName(const SharedMemory& object, const std::uint32_t role)
        {
            if (!object.valid())
            {
                throw Error{"liveness needs a mapped shared object"};
            }
            return native::derivedObjectName(object.objectNamespace(), object.name(), "lv", role);
        }
    } // namespace

    ProcessIdentity currentProcessIdentity() noexcept
    {
        FILETIME creation{};
        FILETIME exit{};
        FILETIME kernel{};
        FILETIME user{};
        std::uint64_t startToken = 0U;
        if (::GetProcessTimes(::GetCurrentProcess(), &creation, &exit, &kernel, &user) != FALSE)
        {
            startToken = (static_cast<std::uint64_t>(creation.dwHighDateTime) << 32U) |
                         static_cast<std::uint64_t>(creation.dwLowDateTime);
        }
        return ProcessIdentity{static_cast<std::uint64_t>(::GetCurrentProcessId()), 0U, startToken};
    }

    LivenessToken::LivenessToken() noexcept : handle_{0}, role_{0U} {}

    LivenessToken::LivenessToken(const SharedMemory& object, const std::uint32_t role, const ObjectAccess& access)
        : handle_{0}, role_{role}
    {
        const std::string name = livenessMutexName(object, role);
        native::SecurityAttributes security{access.windowsSecurityDescriptor};
        // Opens an existing mutex with MutexAccess only, where CreateMutexA would ask for MUTEX_ALL_ACCESS.
        HANDLE const mutex =
            ::CreateMutexExA(security.get(), name.c_str(), CREATE_MUTEX_INITIAL_OWNER, native::MutexAccess);
        if (mutex == nullptr)
        {
            throwSystemError("CreateMutexExA liveness token");
        }
        if (::GetLastError() == ERROR_ALREADY_EXISTS)
        {
            // An existing mutex is not acquired at creation: take it when its previous owner released it or died.
            const DWORD result = ::WaitForSingleObject(mutex, 0U);
            if ((result != WAIT_OBJECT_0) && (result != WAIT_ABANDONED))
            {
                static_cast<void>(::CloseHandle(mutex));
                throw Error{"liveness token is held by another owner"};
            }
        }
        handle_ = asInteger(mutex);
    }

    LivenessToken::~LivenessToken() noexcept
    {
        release();
    }

    LivenessToken::LivenessToken(LivenessToken&& other) noexcept : handle_{other.handle_}, role_{other.role_}
    {
        other.handle_ = 0;
    }

    LivenessToken& LivenessToken::operator=(LivenessToken&& other) noexcept
    {
        if (this != &other)
        {
            release();
            handle_ = other.handle_;
            role_ = other.role_;
            other.handle_ = 0;
        }
        return *this;
    }

    bool LivenessToken::valid() const noexcept
    {
        return handle_ != 0;
    }

    void LivenessToken::release() noexcept
    {
        if (handle_ != 0)
        {
            // Fails when called from a thread that does not own the mutex; it is then released when the owner exits.
            static_cast<void>(::ReleaseMutex(asHandle(handle_)));
            static_cast<void>(::CloseHandle(asHandle(handle_)));
            handle_ = 0;
        }
    }

    PeerWatch::PeerWatch() noexcept : handle_{0}, pidDescriptor_{-1}, role_{0U} {}

    PeerWatch::PeerWatch(const SharedMemory& object, const std::uint32_t peerRole, const ProcessIdentity& peer)
        : handle_{0}, pidDescriptor_{-1}, role_{peerRole}
    {
        static_cast<void>(peer);
        const std::string name = livenessMutexName(object, peerRole);
        HANDLE const mutex = ::OpenMutexA(native::MutexAccess, FALSE, name.c_str());
        if (mutex == nullptr)
        {
            throwSystemError("OpenMutexA peer liveness token");
        }
        handle_ = asInteger(mutex);
    }

    PeerWatch::~PeerWatch() noexcept
    {
        release();
    }

    PeerWatch::PeerWatch(PeerWatch&& other) noexcept
        : handle_{other.handle_}, pidDescriptor_{other.pidDescriptor_}, role_{other.role_}
    {
        other.handle_ = 0;
    }

    PeerWatch& PeerWatch::operator=(PeerWatch&& other) noexcept
    {
        if (this != &other)
        {
            release();
            handle_ = other.handle_;
            pidDescriptor_ = other.pidDescriptor_;
            role_ = other.role_;
            other.handle_ = 0;
        }
        return *this;
    }

    bool PeerWatch::isAlive() noexcept
    {
        if (handle_ == 0)
        {
            return false;
        }
        const DWORD result = ::WaitForSingleObject(asHandle(handle_), 0U);
        if (result == WAIT_TIMEOUT)
        {
            return true;
        }
        if ((result == WAIT_OBJECT_0) || (result == WAIT_ABANDONED))
        {
            static_cast<void>(::ReleaseMutex(asHandle(handle_)));
        }
        return false;
    }

    void* PeerWatch::waitHandle() const noexcept
    {
        return asHandle(handle_);
    }

    void PeerWatch::release() noexcept
    {
        if (handle_ != 0)
        {
            static_cast<void>(::CloseHandle(asHandle(handle_)));
            handle_ = 0;
        }
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
