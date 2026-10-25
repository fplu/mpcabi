// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "../../os/windows/kernel_object.hpp"

#include <cstdint>
#include <exception>
#include <mpcabi/os/error.hpp>
#include <mpcabi/thread/error.hpp>
#include <mpcabi/thread/shared_mutex.hpp>
#include <string>
#include <windows.h>

namespace mpcabi::thread
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        constexpr std::uint32_t WordUninitialized = 0U;
        constexpr std::uint32_t WordReady = 1U;
        constexpr std::uint32_t WordInitializing = 2U;

        HANDLE asHandle(void* const handle) noexcept
        {
            return static_cast<HANDLE>(handle);
        }

        /// Name of the kernel mutex; a process-local mutex is named after the process and the word address.
        std::string kernelMutexName(const SharedMutexWord& word, const char* const objectName, const std::uint32_t role,
                                    const os::ObjectAccess& access)
        {
            if (objectName != nullptr)
            {
                return os::native::derivedObjectName(access.objectNamespace, objectName, "mx", role);
            }
            return "Local\\mpcabi.mx." + std::to_string(::GetCurrentProcessId()) + "." +
                   std::to_string(reinterpret_cast<std::uintptr_t>(&word));
        }
    } // namespace

    void initializeSharedMutexWord(SharedMutexWord& word)
    {
        std::uint32_t expected = WordUninitialized;
        if (!word.state.compare_exchange_strong(expected, WordInitializing, std::memory_order_acq_rel,
                                                std::memory_order_acquire))
        {
            throw SharedSyncError{"shared mutex word is already initialized"};
        }
        word.poisoned.store(0U, std::memory_order_relaxed);
        word.priorityInheritance = 0U;
        word.reserved = 0U;
        word.creatorPidNamespace = 0U;
        word.state.store(WordReady, std::memory_order_release);
    }

    SharedMutexRef::SharedMutexRef(SharedMutexWord& word, const char* const objectName, const std::uint32_t role,
                                   const os::ObjectAccess& access)
        : word_{&word}, handle_{nullptr}, inconsistent_{false}
    {
        if (word.state.load(std::memory_order_acquire) != WordReady)
        {
            throw SharedSyncError{"shared mutex word is not initialized"};
        }
        const std::string name = kernelMutexName(word, objectName, role, access);
        os::native::SecurityAttributes security{access.windowsSecurityDescriptor};
        // Opens an existing mutex with MutexAccess only, where CreateMutexA would ask for MUTEX_ALL_ACCESS.
        HANDLE const mutex = ::CreateMutexExA(security.get(), name.c_str(), 0U, os::native::MutexAccess);
        if (mutex == nullptr)
        {
            os::throwSystemError("CreateMutexExA shared mutex");
        }
        handle_ = static_cast<void*>(mutex);
    }

    SharedMutexRef::~SharedMutexRef() noexcept
    {
        if (handle_ != nullptr)
        {
            static_cast<void>(::CloseHandle(asHandle(handle_)));
        }
    }

    LockResult SharedMutexRef::lock() noexcept
    {
        if (poisoned())
        {
            return LockResult::Poisoned;
        }
        const DWORD result = ::WaitForSingleObject(asHandle(handle_), INFINITE);
        if ((result != WAIT_OBJECT_0) && (result != WAIT_ABANDONED))
        {
            std::terminate();
        }
        if (poisoned())
        {
            static_cast<void>(::ReleaseMutex(asHandle(handle_)));
            return LockResult::Poisoned;
        }
        // Set on every acquisition: a thread that got OwnerDied through this Ref may have exited holding the mutex
        // without deciding, and another handle has recovered it since.
        inconsistent_ = (result == WAIT_ABANDONED);
        return inconsistent_ ? LockResult::OwnerDied : LockResult::Acquired;
    }

    void SharedMutexRef::unlock() noexcept
    {
        if (inconsistent_)
        {
            inconsistent_ = false;
            word_->poisoned.store(1U, std::memory_order_release);
        }
        if (::ReleaseMutex(asHandle(handle_)) == FALSE)
        {
            std::terminate();
        }
    }

    void SharedMutexRef::markConsistent() noexcept
    {
        inconsistent_ = false;
    }

    void SharedMutexRef::poison() noexcept
    {
        inconsistent_ = false;
        word_->poisoned.store(1U, std::memory_order_release);
        if (::ReleaseMutex(asHandle(handle_)) == FALSE)
        {
            std::terminate();
        }
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::thread
