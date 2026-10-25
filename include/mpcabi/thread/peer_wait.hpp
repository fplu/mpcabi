// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Sleeping on a doorbell word while watching the peer process, for connection watcher threads.

#pragma once

#include <chrono>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/os/liveness.hpp>
#include <mpcabi/thread/wait_word.hpp>

namespace mpcabi::thread
{
    MPCABI_BEGIN_NAMESPACE

    /// Why waitForDoorbellOrPeer() returned.
    enum class PeerWaitResult
    {
        /// The doorbell was rung or changed (possibly spuriously): re-scan it.
        Signaled,

        /// The peer process died or released its liveness token.
        PeerDied,

        /// Linux only: `period` passed with neither event; the peer is alive.
        PeriodElapsed,

        /// The doorbell handle is broken (SharedWaitWordRef::broken()): the wait failed and says nothing about the
        /// peer. Treat the connection as broken.
        Failed
    };

    /// Sleeps while `doorbell` holds `seen`, until it is rung, the peer is gone, or (Linux) `period` passed.
    ///
    /// Windows sleeps on the doorbell and the peer liveness mutex together, so peer death ends the wait at once and
    /// `period` is ignored. Linux sleeps on the futex for at most `period`, then probes the peer, so a death is seen
    /// within one period.
    MPCABI_API PeerWaitResult waitForDoorbellOrPeer(SharedWaitWordRef& doorbell, std::uint32_t seen,
                                                    os::PeerWatch& peer, std::chrono::milliseconds period) noexcept;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::thread
