// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Advanced support API used by mpcabi.

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mpcabi/detail/deadline.hpp>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/detail/object_representation.hpp>
#include <new>
#include <stdexcept>

namespace mpcabi::os
{

    /// State of a shared-memory control block initialization sequence.
    enum class SharedInitializationState : std::uint32_t
    {
        /// No process owns initialization yet.
        Empty = 0U,

        /// One process is constructing the shared control block.
        Initializing = 1U,

        /// The shared control block is fully initialized.
        Ready = 2U,

        /// Initialization failed and openers must reject the object.
        Failed = 3U
    };

    /// Result of acquiring shared-memory initialization ownership.
    enum class SharedInitializationRole
    {
        /// This process must initialize the object.
        Creator,

        /// Another process initialized the object.
        Opener
    };

    /// Maximum time spent waiting for another process to finish initialization during open/connect.
    constexpr std::uint32_t DefaultInitializationTimeoutMs = 5000U;

    /// Returns the integer representation stored in shared initialization atomics.
    constexpr std::uint32_t sharedInitializationStateValue(const SharedInitializationState state) noexcept
    {
        return static_cast<std::uint32_t>(state);
    }

    /// Returns true when a raw shared-initialization state represents a failed initializer.
    constexpr bool isSharedInitializationFailed(const std::uint32_t state) noexcept
    {
        return state == sharedInitializationStateValue(SharedInitializationState::Failed);
    }

    /// Returns true when a raw shared-initialization state represents a completed initializer.
    constexpr bool isSharedInitializationReady(const std::uint32_t state) noexcept
    {
        return state == sharedInitializationStateValue(SharedInitializationState::Ready);
    }

    /// Returns true when state and magic together describe an initialized shared object of the expected kind.
    template <typename TMagic>
    bool isSharedInitializationReady(const std::atomic<std::uint32_t>& state, const std::atomic<TMagic>& magic,
                                     const TMagic expectedMagic) noexcept
    {
        return isSharedInitializationReady(state.load(std::memory_order_acquire)) &&
               (magic.load(std::memory_order_acquire) == expectedMagic);
    }

    /// Reconstructs a shared-initialization state atomic with a named state.
    inline void reconstructSharedInitializationState(std::atomic<std::uint32_t>& state,
                                                    const SharedInitializationState value) noexcept
    {
        new (&state) std::atomic<std::uint32_t>{sharedInitializationStateValue(value)};
    }

    /// Ensures that the atomic initialization-state object exists without overwriting a concurrent owner.
    inline void prepareSharedInitializationState(std::atomic<std::uint32_t>& state) noexcept
    {
        std::uint32_t rawState = 0U;
        mpcabi::detail::copyBytes(&rawState, &state, sizeof(rawState));
        if (rawState == sharedInitializationStateValue(SharedInitializationState::Empty))
        {
            reconstructSharedInitializationState(state, SharedInitializationState::Empty);
        }
    }

    /// Publishes one shared-initialization state.
    inline void publishSharedInitializationState(std::atomic<std::uint32_t>& state,
                                                const SharedInitializationState value) noexcept
    {
        state.store(sharedInitializationStateValue(value), std::memory_order_release);
    }

    /// Acquires initialization ownership or waits for a concurrent creator.
    template <typename TMagic>
    SharedInitializationRole acquireSharedInitialization(std::atomic<std::uint32_t>& state,
                                                         const std::atomic<TMagic>& magic, const TMagic expectedMagic,
                                                         const std::uint32_t timeoutMs = DefaultInitializationTimeoutMs)
    {
        if (isSharedInitializationReady(state, magic, expectedMagic))
        {
            return SharedInitializationRole::Opener;
        }

        std::uint32_t expected = sharedInitializationStateValue(SharedInitializationState::Empty);
        if (state.compare_exchange_strong(
                expected, sharedInitializationStateValue(SharedInitializationState::Initializing),
                std::memory_order_acq_rel, std::memory_order_acquire))
        {
            return SharedInitializationRole::Creator;
        }

        const auto deadline = mpcabi::detail::makeDeadline(std::chrono::milliseconds{timeoutMs});
        for (;;)
        {
            const std::uint32_t current = state.load(std::memory_order_acquire);
            if (isSharedInitializationReady(current) && (magic.load(std::memory_order_acquire) == expectedMagic))
            {
                return SharedInitializationRole::Opener;
            }
            if (isSharedInitializationFailed(current))
            {
                mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::RuntimeError,
                                             "shared initialization failed");
                throw std::runtime_error{"shared initialization failed"};
            }
            if (mpcabi::detail::hasDeadlineExpired(deadline))
            {
                mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::Timeout,
                                             "timeout while waiting for shared initialization");
                throw std::runtime_error{"timeout while waiting for shared initialization"};
            }
            mpcabi::detail::sleepBeforeDeadlineRetry(deadline);
        }
    }

    /// Publishes successful initialization.
    inline void publishSharedInitializationReady(std::atomic<std::uint32_t>& state) noexcept
    {
        publishSharedInitializationState(state, SharedInitializationState::Ready);
    }

    /// Publishes failed initialization.
    inline void publishSharedInitializationFailed(std::atomic<std::uint32_t>& state) noexcept
    {
        publishSharedInitializationState(state, SharedInitializationState::Failed);
    }

} // namespace mpcabi::os
