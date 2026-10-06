// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief POSIX implementation of LocalMutex.

#include <cerrno>
#include <exception>
#include <mpcabi/thread/local_mutex.hpp>
#include <mpcabi/thread/shared_sync.hpp>
#include <new>
#include <pthread.h>

namespace mpcabi::thread
{

    struct LocalMutex::Native final
    {
        pthread_mutex_t mutex;
    };

    LocalMutex::LocalMutex() : native_{new Native{}}
    {
        pthread_mutexattr_t attributes{};
        if (::pthread_mutexattr_init(&attributes) != 0)
        {
            delete native_;
            native_ = nullptr;
            throw SharedSyncError{"pthread_mutexattr_init failed"};
        }
        if (::pthread_mutexattr_setprotocol(&attributes, PTHREAD_PRIO_INHERIT) != 0)
        {
            static_cast<void>(::pthread_mutexattr_destroy(&attributes));
            delete native_;
            native_ = nullptr;
            throw SharedSyncError{"pthread_mutexattr_setprotocol(PTHREAD_PRIO_INHERIT) failed"};
        }
        if (::pthread_mutex_init(&native_->mutex, &attributes) != 0)
        {
            static_cast<void>(::pthread_mutexattr_destroy(&attributes));
            delete native_;
            native_ = nullptr;
            throw SharedSyncError{"pthread_mutex_init failed"};
        }
        if (::pthread_mutexattr_destroy(&attributes) != 0)
        {
            static_cast<void>(::pthread_mutex_destroy(&native_->mutex));
            delete native_;
            native_ = nullptr;
            throw SharedSyncError{"pthread_mutexattr_destroy failed"};
        }
    }

    LocalMutex::~LocalMutex() noexcept
    {
        if (native_ != nullptr)
        {
            if (::pthread_mutex_destroy(&native_->mutex) != 0)
            {
                std::terminate();
            }
            delete native_;
            native_ = nullptr;
        }
    }

    void LocalMutex::lock() noexcept
    {
        if (::pthread_mutex_lock(&native_->mutex) != 0)
        {
            std::terminate();
        }
    }

    bool LocalMutex::try_lock() noexcept
    {
        const int result = ::pthread_mutex_trylock(&native_->mutex);
        if (result == 0)
        {
            return true;
        }
        if (result == EBUSY)
        {
            return false;
        }
        std::terminate();
    }

    void LocalMutex::unlock() noexcept
    {
        if (::pthread_mutex_unlock(&native_->mutex) != 0)
        {
            std::terminate();
        }
    }

} // namespace mpcabi::thread
