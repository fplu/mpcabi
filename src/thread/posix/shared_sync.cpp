// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <mpcabi/thread/shared_sync.hpp>
#include <mpcabi/thread/detail/shared_sync_initialization.hpp>

#include <cerrno>
#include <chrono>
#include <ctime>
#include <exception>
#include <pthread.h>

namespace mpcabi::thread
{
namespace
{
    static_assert(sizeof(pthread_mutex_t) <= SharedPriorityMutexNativeBytes,
                  "SharedPriorityMutexNativeBytes is too small for pthread_mutex_t");
    static_assert(alignof(pthread_mutex_t) <= alignof(::max_align_t),
                  "SharedPriorityMutexWord native storage is under-aligned for pthread_mutex_t");
    static_assert(sizeof(pthread_cond_t) <= SharedConditionVariableNativeBytes,
                  "SharedConditionVariableNativeBytes is too small for pthread_cond_t");
    static_assert(alignof(pthread_cond_t) <= alignof(::max_align_t),
                  "SharedConditionVariableWord native storage is under-aligned for pthread_cond_t");

#if defined(CLOCK_MONOTONIC) && defined(_POSIX_CLOCK_SELECTION) && (_POSIX_CLOCK_SELECTION >= 0)
    constexpr clockid_t ConditionClock = CLOCK_MONOTONIC;
#else
    constexpr clockid_t ConditionClock = CLOCK_REALTIME;
#endif

    pthread_mutex_t* nativeMutex(SharedPriorityMutexWord& word) noexcept
    {
        return reinterpret_cast<pthread_mutex_t*>(word.nativeStorage.data());
    }

    pthread_cond_t* nativeCondition(SharedConditionVariableWord& word) noexcept
    {
        return reinterpret_cast<pthread_cond_t*>(word.nativeStorage.data());
    }


    timespec addDurationToTimespec(timespec base, const std::chrono::nanoseconds duration) noexcept
    {
        const std::uint64_t baseNanoseconds = static_cast<std::uint64_t>(base.tv_nsec);
        const std::uint64_t extraNanoseconds = static_cast<std::uint64_t>(duration.count());
        const std::uint64_t nanoseconds = baseNanoseconds + (extraNanoseconds % 1000000000ULL);
        base.tv_sec += static_cast<time_t>(extraNanoseconds / 1000000000ULL);
        base.tv_sec += static_cast<time_t>(nanoseconds / 1000000000ULL);
        base.tv_nsec = static_cast<long>(nanoseconds % 1000000000ULL);
        return base;
    }

    timespec makeAbsoluteConditionTimeout(const std::chrono::steady_clock::time_point deadline) noexcept
    {
        timespec absolute{};
        if (::clock_gettime(ConditionClock, &absolute) != 0)
        {
            return absolute;
        }

        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        if (deadline <= now)
        {
            return absolute;
        }
        return addDurationToTimespec(absolute, std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now));
    }

}

void initializeSharedPriorityMutex(SharedPriorityMutexWord& word, const char* const name)
{
    static_cast<void>(name);
    if (!detail::beginSharedSyncInitialization(word.initialized))
    {
        return;
    }

    pthread_mutexattr_t attributes{};
    if (::pthread_mutexattr_init(&attributes) != 0)
    {
        detail::publishSharedSyncUninitialized(word.initialized);
        throw SharedSyncError{"pthread_mutexattr_init failed"};
    }
    if (::pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED) != 0)
    {
        static_cast<void>(::pthread_mutexattr_destroy(&attributes));
        detail::publishSharedSyncUninitialized(word.initialized);
        throw SharedSyncError{"pthread_mutexattr_setpshared failed"};
    }
    if (::pthread_mutexattr_setprotocol(&attributes, PTHREAD_PRIO_INHERIT) != 0)
    {
        static_cast<void>(::pthread_mutexattr_destroy(&attributes));
        detail::publishSharedSyncUninitialized(word.initialized);
        throw SharedSyncError{"pthread_mutexattr_setprotocol(PTHREAD_PRIO_INHERIT) failed"};
    }
    if (::pthread_mutex_init(nativeMutex(word), &attributes) != 0)
    {
        static_cast<void>(::pthread_mutexattr_destroy(&attributes));
        detail::publishSharedSyncUninitialized(word.initialized);
        throw SharedSyncError{"pthread_mutex_init failed"};
    }
    if (::pthread_mutexattr_destroy(&attributes) != 0)
    {
        detail::publishSharedSyncUninitialized(word.initialized);
        throw SharedSyncError{"pthread_mutexattr_destroy failed"};
    }
    detail::publishSharedSyncInitialized(word.initialized);
}

void initializeSharedConditionVariable(SharedConditionVariableWord& word, const char* const name)
{
    static_cast<void>(name);
    if (!detail::beginSharedSyncInitialization(word.initialized))
    {
        return;
    }

    detail::prepareSharedConditionVariableCounters(word);
    pthread_condattr_t attributes{};
    if (::pthread_condattr_init(&attributes) != 0)
    {
        detail::publishSharedSyncUninitialized(word.initialized);
        throw SharedSyncError{"pthread_condattr_init failed"};
    }
    if (::pthread_condattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED) != 0)
    {
        static_cast<void>(::pthread_condattr_destroy(&attributes));
        detail::publishSharedSyncUninitialized(word.initialized);
        throw SharedSyncError{"pthread_condattr_setpshared failed"};
    }
#if defined(CLOCK_MONOTONIC) && defined(_POSIX_CLOCK_SELECTION) && (_POSIX_CLOCK_SELECTION >= 0)
    if (::pthread_condattr_setclock(&attributes, ConditionClock) != 0)
    {
        static_cast<void>(::pthread_condattr_destroy(&attributes));
        detail::publishSharedSyncUninitialized(word.initialized);
        throw SharedSyncError{"pthread_condattr_setclock(CLOCK_MONOTONIC) failed"};
    }
#endif
    if (::pthread_cond_init(nativeCondition(word), &attributes) != 0)
    {
        static_cast<void>(::pthread_condattr_destroy(&attributes));
        detail::publishSharedSyncUninitialized(word.initialized);
        throw SharedSyncError{"pthread_cond_init failed"};
    }
    if (::pthread_condattr_destroy(&attributes) != 0)
    {
        detail::publishSharedSyncUninitialized(word.initialized);
        throw SharedSyncError{"pthread_condattr_destroy failed"};
    }
    detail::publishSharedSyncInitialized(word.initialized);
}

void initializeSharedEvent(SharedEventWord& word, const char* const name, const bool initiallySignaled)
{
    initializeSharedPriorityMutex(word.mutex, name);
    initializeSharedConditionVariable(word.condition, name);
    word.signaled = initiallySignaled ? 1U : 0U;
}

SharedPriorityMutexRef::SharedPriorityMutexRef(SharedPriorityMutexWord& word) : word_{&word}, handle_{nullptr} {}

SharedPriorityMutexRef::~SharedPriorityMutexRef() noexcept = default;

void SharedPriorityMutexRef::lock() noexcept
{
    if (::pthread_mutex_lock(nativeMutex(*word_)) != 0)
    {
        std::terminate();
    }
}

void SharedPriorityMutexRef::unlock() noexcept
{
    if (::pthread_mutex_unlock(nativeMutex(*word_)) != 0)
    {
        std::terminate();
    }
}

SharedPriorityProtocol SharedPriorityMutexRef::protocol() const noexcept
{
    return SharedPriorityProtocol::PriorityInheritance;
}

void* SharedPriorityMutexRef::nativeHandle() noexcept
{
    return nativeMutex(*word_);
}

SharedConditionVariableRef::SharedConditionVariableRef(SharedConditionVariableWord& word)
    : word_{&word}, handle_{nullptr}
{
}

SharedConditionVariableRef::~SharedConditionVariableRef() noexcept = default;

void SharedConditionVariableRef::wait(SharedPriorityMutexRef& mutex) noexcept
{
    if (::pthread_cond_wait(nativeCondition(*word_), static_cast<pthread_mutex_t*>(mutex.nativeHandle())) != 0)
    {
        std::terminate();
    }
}

bool SharedConditionVariableRef::waitFor(SharedPriorityMutexRef& mutex,
                                         const std::uint32_t timeoutMilliseconds) noexcept
{
    return waitUntil(mutex, std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMilliseconds});
}

bool SharedConditionVariableRef::waitUntil(SharedPriorityMutexRef& mutex,
                                           const std::chrono::steady_clock::time_point deadline) noexcept
{
    const timespec absolute = makeAbsoluteConditionTimeout(deadline);
    const int result = ::pthread_cond_timedwait(nativeCondition(*word_),
                                                static_cast<pthread_mutex_t*>(mutex.nativeHandle()), &absolute);
    if (result == 0)
    {
        return true;
    }
    if (result == ETIMEDOUT)
    {
        return false;
    }
    std::terminate();
}

void SharedConditionVariableRef::notifyOne() noexcept
{
    if (::pthread_cond_signal(nativeCondition(*word_)) != 0)
    {
        std::terminate();
    }
}

void SharedConditionVariableRef::notifyAll() noexcept
{
    if (::pthread_cond_broadcast(nativeCondition(*word_)) != 0)
    {
        std::terminate();
    }
}

} // namespace mpcabi::thread
