// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements event.cpp.

#include <mpcabi/os/error.hpp>
#include <mpcabi/os/event.hpp>

#include <exception>
#include <windows.h>

namespace mpcabi::os
{

    /// Windows implementation backed by a manual-reset event handle.
    struct ManualResetEvent::Impl final
    {
        /// Native Windows event handle.
        HANDLE handle;
    };

    /// \brief Implements ManualResetEvent::ManualResetEvent.
    ManualResetEvent::ManualResetEvent(const bool initiallySignaled) : impl_{std::make_unique<Impl>()}
    {
        impl_->handle = ::CreateEventA(nullptr, TRUE, initiallySignaled ? TRUE : FALSE, nullptr);
        if (impl_->handle == nullptr)
        {
            throwSystemError("CreateEventA");
        }
    }

    /// \brief Implements ManualResetEvent::ManualResetEvent.
    ManualResetEvent::~ManualResetEvent()
    {
        if ((impl_ != nullptr) && (impl_->handle != nullptr))
        {
            static_cast<void>(::CloseHandle(impl_->handle));
        }
    }

    /// \brief Implements ManualResetEvent::ManualResetEvent.
    ManualResetEvent::ManualResetEvent(ManualResetEvent&& other) noexcept = default;

    /// \brief Implements ManualResetEvent assignment operator.
    ManualResetEvent& ManualResetEvent::operator=(ManualResetEvent&& other) noexcept = default;

    /// \brief Implements set.
    void ManualResetEvent::set() noexcept
    {
        if (::SetEvent(impl_->handle) == FALSE)
        {
            std::terminate();
        }
    }

    /// \brief Implements reset.
    void ManualResetEvent::reset() noexcept
    {
        if (::ResetEvent(impl_->handle) == FALSE)
        {
            std::terminate();
        }
    }

    /// \brief Implements wait.
    void ManualResetEvent::wait() noexcept
    {
        const DWORD result = ::WaitForSingleObject(impl_->handle, INFINITE);
        if (result != WAIT_OBJECT_0)
        {
            std::terminate();
        }
    }

} // namespace mpcabi::os
