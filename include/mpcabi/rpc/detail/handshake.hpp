// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Small helpers for bounded RPC setup waits.

#pragma once

#include <chrono>
#include <mpcabi/detail/deadline.hpp>
#include <mpcabi/rpc/limits.hpp>

namespace mpcabi::detail
{

    /// Returns the monotonic expiration point for one RPC setup budget.
    inline std::chrono::steady_clock::time_point handshakeDeadline(const HandshakeTimeout timeout) noexcept
    {
        return makeDeadline(timeout.value());
    }

    /// Returns true when a monotonic setup deadline has expired.
    inline bool hasHandshakeExpired(const std::chrono::steady_clock::time_point deadline) noexcept
    {
        return hasDeadlineExpired(deadline);
    }

    /// Sleeps briefly before rechecking a setup condition, without sleeping after the deadline has expired.
    inline void sleepBeforeHandshakeRetry(const std::chrono::steady_clock::time_point deadline) noexcept
    {
        sleepBeforeDeadlineRetry(deadline);
    }

} // namespace mpcabi::detail
