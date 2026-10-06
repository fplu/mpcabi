// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief POSIX implementation of ManualResetEvent.

#include <exception>
#include <mpcabi/os/event.hpp>
#include <mpcabi/thread/shared_sync.hpp>
#include <pthread.h>

namespace mpcabi::os
{

    /// POSIX implementation backed by a configured pthread mutex and condition variable.
    struct ManualResetEvent::Impl final
    {
        /// Mutex protecting the signaled state.
        pthread_mutex_t mutex;

        /// Condition variable used by waiters.
        pthread_cond_t condition;

        /// True when the event is signaled.
        bool signaled;
    };

    ManualResetEvent::ManualResetEvent(const bool initiallySignaled) : impl_{std::make_unique<Impl>()}
    {
        pthread_mutexattr_t mutexAttributes{};
        if (::pthread_mutexattr_init(&mutexAttributes) != 0)
        {
            throw mpcabi::thread::SharedSyncError{"pthread_mutexattr_init failed"};
        }
        if (::pthread_mutexattr_setprotocol(&mutexAttributes, PTHREAD_PRIO_INHERIT) != 0)
        {
            static_cast<void>(::pthread_mutexattr_destroy(&mutexAttributes));
            throw mpcabi::thread::SharedSyncError{"pthread_mutexattr_setprotocol(PTHREAD_PRIO_INHERIT) failed"};
        }
        if (::pthread_mutex_init(&impl_->mutex, &mutexAttributes) != 0)
        {
            static_cast<void>(::pthread_mutexattr_destroy(&mutexAttributes));
            throw mpcabi::thread::SharedSyncError{"pthread_mutex_init failed"};
        }
        if (::pthread_mutexattr_destroy(&mutexAttributes) != 0)
        {
            static_cast<void>(::pthread_mutex_destroy(&impl_->mutex));
            impl_.reset();
            throw mpcabi::thread::SharedSyncError{"pthread_mutexattr_destroy failed"};
        }

        pthread_condattr_t conditionAttributes{};
        if (::pthread_condattr_init(&conditionAttributes) != 0)
        {
            static_cast<void>(::pthread_mutex_destroy(&impl_->mutex));
            impl_.reset();
            throw mpcabi::thread::SharedSyncError{"pthread_condattr_init failed"};
        }
        if (::pthread_cond_init(&impl_->condition, &conditionAttributes) != 0)
        {
            static_cast<void>(::pthread_condattr_destroy(&conditionAttributes));
            static_cast<void>(::pthread_mutex_destroy(&impl_->mutex));
            impl_.reset();
            throw mpcabi::thread::SharedSyncError{"pthread_cond_init failed"};
        }
        if (::pthread_condattr_destroy(&conditionAttributes) != 0)
        {
            static_cast<void>(::pthread_cond_destroy(&impl_->condition));
            static_cast<void>(::pthread_mutex_destroy(&impl_->mutex));
            impl_.reset();
            throw mpcabi::thread::SharedSyncError{"pthread_condattr_destroy failed"};
        }
        impl_->signaled = initiallySignaled;
    }

    ManualResetEvent::~ManualResetEvent()
    {
        if (impl_ != nullptr)
        {
            static_cast<void>(::pthread_cond_destroy(&impl_->condition));
            static_cast<void>(::pthread_mutex_destroy(&impl_->mutex));
        }
    }

    ManualResetEvent::ManualResetEvent(ManualResetEvent&& other) noexcept = default;

    ManualResetEvent& ManualResetEvent::operator=(ManualResetEvent&& other) noexcept = default;

    void ManualResetEvent::set() noexcept
    {
        if (::pthread_mutex_lock(&impl_->mutex) != 0)
        {
            std::terminate();
        }
        impl_->signaled = true;
        if (::pthread_cond_broadcast(&impl_->condition) != 0)
        {
            std::terminate();
        }
        if (::pthread_mutex_unlock(&impl_->mutex) != 0)
        {
            std::terminate();
        }
    }

    void ManualResetEvent::reset() noexcept
    {
        if (::pthread_mutex_lock(&impl_->mutex) != 0)
        {
            std::terminate();
        }
        impl_->signaled = false;
        if (::pthread_mutex_unlock(&impl_->mutex) != 0)
        {
            std::terminate();
        }
    }

    void ManualResetEvent::wait() noexcept
    {
        if (::pthread_mutex_lock(&impl_->mutex) != 0)
        {
            std::terminate();
        }
        while (!impl_->signaled)
        {
            if (::pthread_cond_wait(&impl_->condition, &impl_->mutex) != 0)
            {
                std::terminate();
            }
        }
        if (::pthread_mutex_unlock(&impl_->mutex) != 0)
        {
            std::terminate();
        }
    }

} // namespace mpcabi::os
