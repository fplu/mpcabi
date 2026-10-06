// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Internal monotonic-deadline helpers.

#pragma once

#include <chrono>
#include <thread>

namespace mpcabi::detail
{

    /// Returns a monotonic deadline after the supplied duration.
    template <typename TRep, typename TPeriod>
    std::chrono::steady_clock::time_point makeDeadline(
        const std::chrono::duration<TRep, TPeriod> duration) noexcept
    {
        return std::chrono::steady_clock::now() + duration;
    }

    /// Returns true when a monotonic deadline has expired.
    inline bool hasDeadlineExpired(const std::chrono::steady_clock::time_point deadline) noexcept
    {
        return std::chrono::steady_clock::now() >= deadline;
    }

    /// Sleeps briefly before a deadline-based retry without sleeping past an already expired deadline.
    inline void sleepBeforeDeadlineRetry(
        const std::chrono::steady_clock::time_point deadline,
        const std::chrono::milliseconds retryInterval = std::chrono::milliseconds{1}) noexcept
    {
        if (!hasDeadlineExpired(deadline))
        {
            std::this_thread::sleep_for(retryInterval);
        }
    }

} // namespace mpcabi::detail
