// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <exception>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/event.hpp>
#include <windows.h>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    /// A manual-reset event. The destructor closes the handle, so a replaced event (move assignment) releases it.
    struct ManualResetEvent::Impl final
    {
        Impl() noexcept : handle{nullptr} {}

        ~Impl()
        {
            if (handle != nullptr)
            {
                static_cast<void>(::CloseHandle(handle));
            }
        }

        Impl(const Impl&) = delete;
        Impl& operator=(const Impl&) = delete;

        /// Null until CreateEventA succeeded.
        HANDLE handle;
    };

    ManualResetEvent::ManualResetEvent(const bool initiallySignaled) : impl_{std::make_unique<Impl>()}
    {
        impl_->handle = ::CreateEventA(nullptr, TRUE, initiallySignaled ? TRUE : FALSE, nullptr);
        if (impl_->handle == nullptr)
        {
            throwSystemError("CreateEventA");
        }
    }

    ManualResetEvent::~ManualResetEvent() = default;

    ManualResetEvent::ManualResetEvent(ManualResetEvent&& other) noexcept = default;

    ManualResetEvent& ManualResetEvent::operator=(ManualResetEvent&& other) noexcept = default;

    void ManualResetEvent::set() noexcept
    {
        if (::SetEvent(impl_->handle) == FALSE)
        {
            std::terminate();
        }
    }

    void ManualResetEvent::reset() noexcept
    {
        if (::ResetEvent(impl_->handle) == FALSE)
        {
            std::terminate();
        }
    }

    void ManualResetEvent::wait() noexcept
    {
        const DWORD result = ::WaitForSingleObject(impl_->handle, INFINITE);
        if (result != WAIT_OBJECT_0)
        {
            std::terminate();
        }
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
