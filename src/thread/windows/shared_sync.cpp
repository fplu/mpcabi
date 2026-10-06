// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <mpcabi/thread/shared_sync.hpp>
#include <mpcabi/thread/detail/shared_sync_initialization.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>

#include <windows.h>

namespace mpcabi::thread
{
namespace
{
    static_assert(sizeof(HANDLE) <= sizeof(void*), "HANDLE must fit in SharedPriorityMutexRef::handle_");

    HANDLE asHandle(void* const handle) noexcept
    {
        return static_cast<HANDLE>(handle);
    }

    void* asOpaqueHandle(HANDLE const handle) noexcept
    {
        return static_cast<void*>(handle);
    }

    std::size_t appendSharedSyncName(std::array<char, MaxSharedSyncNameBytes>& target, std::size_t index,
                                     const char* const source) noexcept
    {
        if (source == nullptr)
        {
            return index;
        }
        for (std::size_t sourceIndex = 0U; (source[sourceIndex] != '\0') && (index + 1U < target.size());
             ++sourceIndex)
        {
            target[index] = source[sourceIndex];
            ++index;
        }
        return index;
    }

    void copySharedSyncName(std::array<char, MaxSharedSyncNameBytes>& target, const char* const source) noexcept
    {
        target.fill('\0');
        const std::size_t end = appendSharedSyncName(target, 0U, source);
        target[end] = '\0';
    }

    void copyDerivedSharedSyncName(std::array<char, MaxSharedSyncNameBytes>& target, const char* const source,
                                   const char* const suffix) noexcept
    {
        target.fill('\0');
        const std::size_t sourceEnd = appendSharedSyncName(target, 0U, source);
        const std::size_t suffixEnd = appendSharedSyncName(target, sourceEnd, suffix);
        target[suffixEnd] = '\0';
    }

    constexpr DWORD MaxFiniteWaitMilliseconds = INFINITE - 1U;

    DWORD remainingMillisecondsUntil(const std::chrono::steady_clock::time_point deadline) noexcept
    {
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        if (deadline <= now)
        {
            return 0U;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        if (remaining.count() >= static_cast<long long>(MaxFiniteWaitMilliseconds))
        {
            return MaxFiniteWaitMilliseconds;
        }
        return static_cast<DWORD>(remaining.count() + 1LL);
    }

}

void initializeSharedPriorityMutex(SharedPriorityMutexWord& word, const char* const name)
{
    if (!detail::beginSharedSyncInitialization(word.initialized))
    {
        return;
    }
    copySharedSyncName(word.name, name);
    detail::publishSharedSyncInitialized(word.initialized);
}

void initializeSharedConditionVariable(SharedConditionVariableWord& word, const char* const name)
{
    if (!detail::beginSharedSyncInitialization(word.initialized))
    {
        return;
    }
    copyDerivedSharedSyncName(word.semaphoreName, name, ".cv.sem");
    detail::prepareSharedConditionVariableCounters(word);
    detail::publishSharedSyncInitialized(word.initialized);
}

void initializeSharedEvent(SharedEventWord& word, const char* const name, const bool initiallySignaled)
{
    initializeSharedPriorityMutex(word.mutex, name);
    initializeSharedConditionVariable(word.condition, name);
    word.signaled = initiallySignaled ? 1U : 0U;
}

SharedPriorityMutexRef::SharedPriorityMutexRef(SharedPriorityMutexWord& word) : word_{&word}, handle_{nullptr}
{
    HANDLE const handle = ::CreateMutexA(nullptr, FALSE, word.name.data());
    if (handle == nullptr)
    {
        throw SharedSyncError{"CreateMutexA failed"};
    }
    handle_ = asOpaqueHandle(handle);
}

SharedPriorityMutexRef::~SharedPriorityMutexRef() noexcept
{
    if (handle_ != nullptr)
    {
        static_cast<void>(::CloseHandle(asHandle(handle_)));
    }
}

void SharedPriorityMutexRef::lock() noexcept
{
    const DWORD result = ::WaitForSingleObject(asHandle(handle_), INFINITE);
    if ((result != WAIT_OBJECT_0) && (result != WAIT_ABANDONED))
    {
        std::terminate();
    }
}

void SharedPriorityMutexRef::unlock() noexcept
{
    if (::ReleaseMutex(asHandle(handle_)) == FALSE)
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
    return handle_;
}

SharedConditionVariableRef::SharedConditionVariableRef(SharedConditionVariableWord& word)
    : word_{&word}, handle_{nullptr}
{
    HANDLE const semaphore = ::CreateSemaphoreA(nullptr, 0L, 0x7fffffffL, word.semaphoreName.data());
    if (semaphore == nullptr)
    {
        throw SharedSyncError{"CreateSemaphoreA for condition variable failed"};
    }
    handle_ = asOpaqueHandle(semaphore);
}

SharedConditionVariableRef::~SharedConditionVariableRef() noexcept
{
    if (handle_ != nullptr)
    {
        static_cast<void>(::CloseHandle(asHandle(handle_)));
    }
}

void SharedConditionVariableRef::wait(SharedPriorityMutexRef& mutex) noexcept
{
    static_cast<void>(waitFor(mutex, INFINITE));
}

bool SharedConditionVariableRef::waitFor(SharedPriorityMutexRef& mutex,
                                         const std::uint32_t timeoutMilliseconds) noexcept
{
    const std::uint32_t observedSequence = word_->sequence.load(std::memory_order_acquire);
    word_->waiters.fetch_add(1U, std::memory_order_acq_rel);
    mutex.unlock();
    const DWORD result = ::WaitForSingleObject(asHandle(handle_), timeoutMilliseconds);
    mutex.lock();
    word_->waiters.fetch_sub(1U, std::memory_order_acq_rel);

    if (result == WAIT_OBJECT_0)
    {
        return true;
    }
    if (result == WAIT_TIMEOUT)
    {
        return word_->sequence.load(std::memory_order_acquire) != observedSequence;
    }
    std::terminate();
}

bool SharedConditionVariableRef::waitUntil(SharedPriorityMutexRef& mutex,
                                           const std::chrono::steady_clock::time_point deadline) noexcept
{
    for (;;)
    {
        if (waitFor(mutex, remainingMillisecondsUntil(deadline)))
        {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline)
        {
            return false;
        }
    }
}

void SharedConditionVariableRef::notifyOne() noexcept
{
    word_->sequence.fetch_add(1U, std::memory_order_acq_rel);
    if (word_->waiters.load(std::memory_order_acquire) == 0U)
    {
        return;
    }
    if (::ReleaseSemaphore(asHandle(handle_), 1L, nullptr) == FALSE)
    {
        std::terminate();
    }
}

void SharedConditionVariableRef::notifyAll() noexcept
{
    word_->sequence.fetch_add(1U, std::memory_order_acq_rel);
    const std::uint32_t waiterCount = word_->waiters.load(std::memory_order_acquire);
    if (waiterCount == 0U)
    {
        return;
    }
    const LONG releaseCount = static_cast<LONG>(std::min<std::uint32_t>(waiterCount, 0x7fffffffU));
    if (::ReleaseSemaphore(asHandle(handle_), releaseCount, nullptr) == FALSE)
    {
        std::terminate();
    }
}

} // namespace mpcabi::thread
