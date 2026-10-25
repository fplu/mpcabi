// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// A process-local manual-reset event.

#pragma once

#include <memory>
#include <mpcabi/config.hpp>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    /// Process-local manual-reset event: it stays signaled from set() until reset().
    /// \par Thread safety
    /// set(), reset() and wait() are thread-safe.
    class ManualResetEvent final
    {
      public:
        /// \throws os::Error (Windows) or thread::SharedSyncError (POSIX) when the platform refuses the event
        MPCABI_API explicit ManualResetEvent(bool initiallySignaled = false);

        MPCABI_API ~ManualResetEvent();

        ManualResetEvent(const ManualResetEvent&) = delete;
        ManualResetEvent& operator=(const ManualResetEvent&) = delete;

        MPCABI_API ManualResetEvent(ManualResetEvent&& other) noexcept;

        MPCABI_API ManualResetEvent& operator=(ManualResetEvent&& other) noexcept;

        MPCABI_API void set() noexcept;

        MPCABI_API void reset() noexcept;

        /// Waits until the event is signaled, without timeout.
        MPCABI_API void wait() noexcept;

      private:
        struct Impl;

        std::unique_ptr<Impl> impl_;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
