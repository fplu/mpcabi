// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <mpcabi/thread/shared_mutex.hpp>

namespace mpcabi::thread
{
    MPCABI_BEGIN_NAMESPACE

    bool SharedMutexRef::poisoned() const noexcept
    {
        return word_->poisoned.load(std::memory_order_acquire) != 0U;
    }

    SharedMutexGuard::SharedMutexGuard(SharedMutexRef& mutex) noexcept
        : mutex_{&mutex}, result_{mutex.lock()}, owns_{result_ != LockResult::Poisoned}
    {
    }

    SharedMutexGuard::~SharedMutexGuard() noexcept
    {
        unlock();
    }

    LockResult SharedMutexGuard::result() const noexcept
    {
        return result_;
    }

    bool SharedMutexGuard::ownsLock() const noexcept
    {
        return owns_;
    }

    void SharedMutexGuard::markConsistent() noexcept
    {
        if (owns_)
        {
            mutex_->markConsistent();
        }
    }

    void SharedMutexGuard::poison() noexcept
    {
        if (owns_)
        {
            owns_ = false;
            mutex_->poison();
        }
    }

    void SharedMutexGuard::unlock() noexcept
    {
        if (owns_)
        {
            owns_ = false;
            mutex_->unlock();
        }
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::thread
