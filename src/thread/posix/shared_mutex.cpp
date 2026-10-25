// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <cerrno>
#include <cstdint>
#include <exception>
#include <mpcabi/os/liveness.hpp>
#include <mpcabi/thread/error.hpp>
#include <mpcabi/thread/shared_mutex.hpp>
#include <pthread.h>

namespace mpcabi::thread
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        constexpr std::uint32_t WordUninitialized = 0U;
        constexpr std::uint32_t WordReady = 1U;
        constexpr std::uint32_t WordInitializing = 2U;

        static_assert(sizeof(pthread_mutex_t) <= sizeof(SharedMutexWord::native),
                      "SharedMutexWord::native is too small for pthread_mutex_t");
        static_assert(alignof(pthread_mutex_t) <= alignof(SharedMutexWord),
                      "SharedMutexWord::native is under-aligned for pthread_mutex_t");

        pthread_mutex_t* nativeMutex(SharedMutexWord& word) noexcept
        {
            return reinterpret_cast<pthread_mutex_t*>(word.native.data());
        }

        /// Initializes a process-shared PTHREAD_MUTEX_ROBUST mutex and records whether it got priority inheritance;
        /// returns the pthread error code.
        int initializeNative(SharedMutexWord& word) noexcept
        {
            pthread_mutexattr_t attributes{};
            int result = ::pthread_mutexattr_init(&attributes);
            if (result != 0)
            {
                return result;
            }
            result = ::pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED);
            if (result == 0)
            {
                result = ::pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
            }
#if MPCABI_POSIX_PRIORITY_INHERITANCE
            // Priority inheritance is best effort: a platform that refuses it gets a mutex without it.
            bool inherit = (result == 0) && (::pthread_mutexattr_setprotocol(&attributes, PTHREAD_PRIO_INHERIT) == 0);
#else
            bool inherit = false;
#endif
            if (result == 0)
            {
                result = ::pthread_mutex_init(nativeMutex(word), &attributes);
                if ((result != 0) && inherit && (::pthread_mutexattr_setprotocol(&attributes, PTHREAD_PRIO_NONE) == 0))
                {
                    inherit = false;
                    result = ::pthread_mutex_init(nativeMutex(word), &attributes);
                }
            }
            static_cast<void>(::pthread_mutexattr_destroy(&attributes));
            word.priorityInheritance = inherit ? 1U : 0U;
            return result;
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
        word.reserved = 0U;
        word.creatorPidNamespace = os::currentProcessIdentity().pidNamespace;
        if (initializeNative(word) != 0)
        {
            word.state.store(WordUninitialized, std::memory_order_release);
            throw SharedSyncError{"pthread_mutex_init for a PTHREAD_MUTEX_ROBUST process-shared mutex failed"};
        }
        word.state.store(WordReady, std::memory_order_release);
    }

    SharedMutexRef::SharedMutexRef(SharedMutexWord& word, const char* const objectName, const std::uint32_t role,
                                   const os::ObjectAccess& access)
        : word_{&word}, handle_{nullptr}, inconsistent_{false}
    {
        static_cast<void>(objectName);
        static_cast<void>(role);
        static_cast<void>(access);
        if (word.state.load(std::memory_order_acquire) != WordReady)
        {
            throw SharedSyncError{"shared mutex word is not initialized"};
        }
        if (word.priorityInheritance != 0U)
        {
            // A contended priority-inheritance lock makes the kernel look up the owner's thread id in the waiter's pid
            // namespace, where it names another thread or none: glibc then aborts or waits forever.
            const std::uint64_t pidNamespace = os::currentProcessIdentity().pidNamespace;
            if ((word.creatorPidNamespace != 0U) && (pidNamespace != 0U) && (pidNamespace != word.creatorPidNamespace))
            {
                throw SharedSyncError{"MPCABI_POSIX_PRIORITY_INHERITANCE=1: a priority-inheritance shared mutex cannot "
                                      "be shared across pid namespaces"};
            }
        }
    }

    SharedMutexRef::~SharedMutexRef() noexcept = default;

    LockResult SharedMutexRef::lock() noexcept
    {
        if (poisoned())
        {
            return LockResult::Poisoned;
        }
        const int result = ::pthread_mutex_lock(nativeMutex(*word_));
        if (result == 0)
        {
            if (poisoned())
            {
                static_cast<void>(::pthread_mutex_unlock(nativeMutex(*word_)));
                return LockResult::Poisoned;
            }
            // A thread that got OwnerDied through this Ref may have exited holding the mutex without deciding, and
            // another handle has recovered it since.
            inconsistent_ = false;
            return LockResult::Acquired;
        }
        if (result == EOWNERDEAD)
        {
            if (poisoned())
            {
                // Unlocking without pthread_mutex_consistent leaves the mutex unrecoverable for good.
                static_cast<void>(::pthread_mutex_unlock(nativeMutex(*word_)));
                return LockResult::Poisoned;
            }
            inconsistent_ = true;
            return LockResult::OwnerDied;
        }
        if (result == ENOTRECOVERABLE)
        {
            word_->poisoned.store(1U, std::memory_order_release);
            return LockResult::Poisoned;
        }
        std::terminate();
    }

    void SharedMutexRef::unlock() noexcept
    {
        if (inconsistent_)
        {
            inconsistent_ = false;
            word_->poisoned.store(1U, std::memory_order_release);
        }
        if (::pthread_mutex_unlock(nativeMutex(*word_)) != 0)
        {
            std::terminate();
        }
    }

    void SharedMutexRef::markConsistent() noexcept
    {
        if (inconsistent_)
        {
            if (::pthread_mutex_consistent(nativeMutex(*word_)) != 0)
            {
                std::terminate();
            }
            inconsistent_ = false;
        }
    }

    void SharedMutexRef::poison() noexcept
    {
        inconsistent_ = false;
        word_->poisoned.store(1U, std::memory_order_release);
        if (::pthread_mutex_unlock(nativeMutex(*word_)) != 0)
        {
            std::terminate();
        }
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::thread
