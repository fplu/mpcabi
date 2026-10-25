// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "../error_platform.hpp"
#include "kernel_object.hpp"

#include <chrono>
#include <mpcabi/os/detail/initialization_gate.hpp>
#include <mpcabi/os/error.hpp>
#include <string>
#include <windows.h>

namespace mpcabi::os::detail
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        std::string gateName(const ObjectNamespace objectNamespace, const char* const objectName)
        {
            return native::derivedObjectName(objectNamespace, objectName, "ig", 0U);
        }

        /// Milliseconds until `deadline`, rounded up so the wait never ends before it, at most the longest finite wait.
        DWORD remainingMilliseconds(const std::chrono::steady_clock::time_point deadline) noexcept
        {
            constexpr DWORD longestFiniteWait = INFINITE - 1U;
            const auto now = std::chrono::steady_clock::now();
            if (deadline <= now)
            {
                return 0U;
            }
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
            return (remaining >= static_cast<long long>(longestFiniteWait)) ? longestFiniteWait
                                                                            : static_cast<DWORD>(remaining);
        }
    } // namespace

    InitializationGate::InitializationGate(const char* const objectName, const ObjectAccess& access) : handle_{nullptr}
    {
        const std::string name = gateName(access.objectNamespace, objectName);
        native::SecurityAttributes security{access.windowsSecurityDescriptor};
        HANDLE const mutex =
            ::CreateMutexExA(security.get(), name.c_str(), CREATE_MUTEX_INITIAL_OWNER, native::MutexAccess);
        if (mutex == nullptr)
        {
            throwSystemError("CreateMutexExA initialization gate");
        }
        if (::GetLastError() == ERROR_ALREADY_EXISTS)
        {
            // Windows opens an existing mutex without making this thread its owner.
            static_cast<void>(::CloseHandle(mutex));
            throw Error{"another process is creating the object", ErrorKind::AlreadyExists,
                        static_cast<int>(ERROR_ALREADY_EXISTS)};
        }
        handle_ = mutex;
    }

    InitializationGate::~InitializationGate() noexcept
    {
        static_cast<void>(::ReleaseMutex(static_cast<HANDLE>(handle_)));
        static_cast<void>(::CloseHandle(static_cast<HANDLE>(handle_)));
    }

    bool InitializationGate::waitForCreator(const char* const objectName, const ObjectNamespace objectNamespace,
                                            const std::chrono::steady_clock::time_point deadline)
    {
        const std::string name = gateName(objectNamespace, objectName);
        HANDLE const mutex = ::OpenMutexA(native::MutexAccess, FALSE, name.c_str());
        if (mutex == nullptr)
        {
            if (::GetLastError() == ERROR_FILE_NOT_FOUND)
            {
                return true;
            }
            throwSystemError("OpenMutexA initialization gate");
        }
        const DWORD result = ::WaitForSingleObject(mutex, remainingMilliseconds(deadline));
        const DWORD error = ::GetLastError();
        if ((result == WAIT_OBJECT_0) || (result == WAIT_ABANDONED))
        {
            // This thread owns the mutex now; holding it would make the next opener wait for this one.
            static_cast<void>(::ReleaseMutex(mutex));
        }
        static_cast<void>(::CloseHandle(mutex));
        if (result == WAIT_FAILED)
        {
            throwSystemError("WaitForSingleObject initialization gate", static_cast<int>(error),
                             classifySystemError(static_cast<int>(error)));
        }
        return result != WAIT_TIMEOUT;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os::detail
