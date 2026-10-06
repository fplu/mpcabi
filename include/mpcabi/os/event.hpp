// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Advanced support API used by mpcabi.

#pragma once

#include <memory>

namespace mpcabi::os
{

    /// Owns a manual-reset event primitive.
    class ManualResetEvent final
    {
      public:
        /// Creates an event with the requested initial state.
        explicit ManualResetEvent(bool initiallySignaled = false);

        /// Releases the event primitive.
        ~ManualResetEvent();

        ManualResetEvent(const ManualResetEvent&) = delete;
        ManualResetEvent& operator=(const ManualResetEvent&) = delete;

        /// Moves an event primitive.
        ManualResetEvent(ManualResetEvent&& other) noexcept;

        /// Move-assigns an event primitive.
        ManualResetEvent& operator=(ManualResetEvent&& other) noexcept;

        /// Sets the event to signaled state.
        void set() noexcept;

        /// Sets the event to non-signaled state.
        void reset() noexcept;

        /// Waits until the event is signaled.
        void wait() noexcept;

      private:
        /// Platform-specific event implementation.
        struct Impl;

        /// Owned platform-specific implementation.
        std::unique_ptr<Impl> impl_;
    };

} // namespace mpcabi::os
