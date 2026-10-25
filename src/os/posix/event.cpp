// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <exception>
#include <mpcabi/os/event.hpp>
#include <mpcabi/thread/error.hpp>
#include <pthread.h>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    /// A pthread mutex and condition variable. The destructor destroys what the constructor initialized, so a
    /// replaced event (move assignment) and a constructor that throws halfway release exactly that.
    struct ManualResetEvent::Impl final
    {
        Impl() noexcept : mutex{}, condition{}, signaled{false}, mutexReady{false}, conditionReady{false} {}

        ~Impl()
        {
            if (conditionReady)
            {
                static_cast<void>(::pthread_cond_destroy(&condition));
            }
            if (mutexReady)
            {
                static_cast<void>(::pthread_mutex_destroy(&mutex));
            }
        }

        Impl(const Impl&) = delete;
        Impl& operator=(const Impl&) = delete;

        /// Guards `signaled`.
        pthread_mutex_t mutex;

        pthread_cond_t condition;

        bool signaled;

        /// pthread_mutex_init succeeded.
        bool mutexReady;

        /// pthread_cond_init succeeded.
        bool conditionReady;
    };

    ManualResetEvent::ManualResetEvent(const bool initiallySignaled) : impl_{std::make_unique<Impl>()}
    {
        pthread_mutexattr_t mutexAttributes{};
        if (::pthread_mutexattr_init(&mutexAttributes) != 0)
        {
            throw mpcabi::thread::SharedSyncError{"pthread_mutexattr_init failed"};
        }
#if MPCABI_POSIX_PRIORITY_INHERITANCE
        // Priority inheritance is best effort: a platform that refuses it gets a plain mutex.
        const bool inherit = ::pthread_mutexattr_setprotocol(&mutexAttributes, PTHREAD_PRIO_INHERIT) == 0;
#else
        const bool inherit = false;
#endif
        int result = ::pthread_mutex_init(&impl_->mutex, &mutexAttributes);
        if ((result != 0) && inherit && (::pthread_mutexattr_setprotocol(&mutexAttributes, PTHREAD_PRIO_NONE) == 0))
        {
            result = ::pthread_mutex_init(&impl_->mutex, &mutexAttributes);
        }
        if (result != 0)
        {
            static_cast<void>(::pthread_mutexattr_destroy(&mutexAttributes));
            throw mpcabi::thread::SharedSyncError{"pthread_mutex_init failed"};
        }
        impl_->mutexReady = true;
        if (::pthread_mutexattr_destroy(&mutexAttributes) != 0)
        {
            throw mpcabi::thread::SharedSyncError{"pthread_mutexattr_destroy failed"};
        }

        pthread_condattr_t conditionAttributes{};
        if (::pthread_condattr_init(&conditionAttributes) != 0)
        {
            throw mpcabi::thread::SharedSyncError{"pthread_condattr_init failed"};
        }
        if (::pthread_cond_init(&impl_->condition, &conditionAttributes) != 0)
        {
            static_cast<void>(::pthread_condattr_destroy(&conditionAttributes));
            throw mpcabi::thread::SharedSyncError{"pthread_cond_init failed"};
        }
        impl_->conditionReady = true;
        if (::pthread_condattr_destroy(&conditionAttributes) != 0)
        {
            throw mpcabi::thread::SharedSyncError{"pthread_condattr_destroy failed"};
        }
        impl_->signaled = initiallySignaled;
    }

    ManualResetEvent::~ManualResetEvent() = default;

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

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
