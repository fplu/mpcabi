// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <exception>
#include <mpcabi/os/error.hpp>
#include <mpcabi/thread/local_mutex.hpp>
#include <new>
#include <windows.h>

namespace mpcabi::thread
{
    MPCABI_BEGIN_NAMESPACE

    struct LocalMutex::Native final
    {
        CRITICAL_SECTION section;
    };

    LocalMutex::LocalMutex() : native_{new Native{}}
    {
        if (::InitializeCriticalSectionAndSpinCount(&native_->section, 4000U) == FALSE)
        {
            delete native_;
            native_ = nullptr;
            mpcabi::os::throwSystemError("InitializeCriticalSectionAndSpinCount");
        }
    }

    LocalMutex::~LocalMutex() noexcept
    {
        if (native_ != nullptr)
        {
            ::DeleteCriticalSection(&native_->section);
            delete native_;
            native_ = nullptr;
        }
    }

    void LocalMutex::lock() noexcept
    {
        ::EnterCriticalSection(&native_->section);
    }

    bool LocalMutex::try_lock() noexcept
    {
        return ::TryEnterCriticalSection(&native_->section) != FALSE;
    }

    void LocalMutex::unlock() noexcept
    {
        ::LeaveCriticalSection(&native_->section);
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::thread
