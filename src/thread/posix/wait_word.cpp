// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <mpcabi/thread/peer_wait.hpp>
#include <mpcabi/thread/wait_word.hpp>

#if !defined(__linux__)
#error "SharedWaitWord needs Linux futexes; this POSIX platform is not supported"
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <ctime>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace mpcabi::thread
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
#if defined(SYS_futex)
        /// Futex call that reads the C library's timespec, except on a 32-bit ABI built with a 64-bit time_t.
        constexpr long NativeFutexSyscall = SYS_futex;
#else
        // 32-bit ABIs added after Linux 5.1 only have the time64 call, and their time_t is 64-bit.
        constexpr long NativeFutexSyscall = SYS_futex_time64;
#endif

#if defined(SYS_futex) && defined(SYS_futex_time64)
        /// A 32-bit ABI built with a 64-bit time_t (_TIME_BITS=64, musl 1.2+), where SYS_futex reads a timespec of two
        /// longs. Calls go through SYS_futex_time64, which kernels before 5.1 lack; those get SYS_futex instead.
        constexpr bool TimeWiderThanFutex = sizeof(time_t) > sizeof(long);

        /// Set once SYS_futex_time64 returned ENOSYS; a kernel does not gain it later.
        std::atomic<bool> futexTime64Missing{false};

        /// The timespec SYS_futex reads on a 32-bit ABI (old_timespec32).
        struct LegacyTimespec final
        {
            long tv_sec;
            long tv_nsec;
        };
#endif

        /// Longest single futex sleep. Longer deadlines sleep in steps, so the timespec arithmetic cannot overflow.
        constexpr std::chrono::seconds MaxSleepStep{3600};

        /// Shared (not FUTEX_PRIVATE_FLAG) futex call on `word`, so sleepers and wakers may be in any process that
        /// maps it. FUTEX_WAIT_BITSET takes an absolute CLOCK_MONOTONIC deadline; null means none.
        long futex(std::atomic<std::uint32_t>& word, const int operation, const std::uint32_t value,
                   const timespec* const deadline) noexcept
        {
            auto* const address = reinterpret_cast<std::uint32_t*>(&word);
#if defined(SYS_futex) && defined(SYS_futex_time64)
            if constexpr (TimeWiderThanFutex)
            {
                if (!futexTime64Missing.load(std::memory_order_relaxed))
                {
                    const long result = ::syscall(SYS_futex_time64, address, operation, value, deadline, nullptr,
                                                  FUTEX_BITSET_MATCH_ANY);
                    if ((result >= 0) || (errno != ENOSYS))
                    {
                        return result;
                    }
                    futexTime64Missing.store(true, std::memory_order_relaxed);
                }
                // CLOCK_MONOTONIC counts from boot, so the seconds fit in a long for 68 years of uptime.
                LegacyTimespec legacy{0L, 0L};
                if (deadline != nullptr)
                {
                    legacy.tv_sec = static_cast<long>(deadline->tv_sec);
                    legacy.tv_nsec = static_cast<long>(deadline->tv_nsec);
                }
                return ::syscall(SYS_futex, address, operation, value, (deadline != nullptr) ? &legacy : nullptr,
                                 nullptr, FUTEX_BITSET_MATCH_ANY);
            }
#endif
            return ::syscall(NativeFutexSyscall, address, operation, value, deadline, nullptr, FUTEX_BITSET_MATCH_ANY);
        }

        /// Absolute CLOCK_MONOTONIC time at the earlier of `deadline` and now + MaxSleepStep.
        timespec monotonicDeadline(const std::chrono::steady_clock::time_point deadline) noexcept
        {
            timespec now{};
            static_cast<void>(::clock_gettime(CLOCK_MONOTONIC, &now));
            auto remaining = deadline - std::chrono::steady_clock::now();
            if (remaining < std::chrono::steady_clock::duration::zero())
            {
                remaining = std::chrono::steady_clock::duration::zero();
            }
            if (remaining > MaxSleepStep)
            {
                remaining = MaxSleepStep;
            }
            const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count() +
                                     static_cast<std::chrono::nanoseconds::rep>(now.tv_nsec);
            timespec result{};
            result.tv_sec = now.tv_sec + static_cast<time_t>(nanoseconds / 1000000000LL);
            result.tv_nsec = static_cast<long>(nanoseconds % 1000000000LL);
            return result;
        }
    } // namespace

    SharedWaitWordRef::SharedWaitWordRef(SharedWaitWord& word, const char* const objectName, const std::uint32_t role,
                                         const WaitWordSide side, const WakeMode mode, const os::ObjectAccess& access)
        : word_{&word}, native_{nullptr}, broken_{false}
    {
        static_cast<void>(objectName);
        static_cast<void>(role);
        static_cast<void>(side);
        static_cast<void>(mode);
        static_cast<void>(access);
    }

    SharedWaitWordRef::~SharedWaitWordRef() noexcept = default;

    SharedWaitWordRef::SharedWaitWordRef(SharedWaitWordRef&& other) noexcept
        : word_{other.word_}, native_{nullptr}, broken_{other.broken_.load(std::memory_order_relaxed)}
    {
    }

    SharedWaitWordRef& SharedWaitWordRef::operator=(SharedWaitWordRef&& other) noexcept
    {
        word_ = other.word_;
        native_ = nullptr;
        broken_.store(other.broken_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return *this;
    }

    WaitResult SharedWaitWordRef::wait(const std::uint32_t seen) noexcept
    {
        if (broken_.load(std::memory_order_acquire))
        {
            return WaitResult::Failed;
        }
        for (;;)
        {
            if (word_->value.load(std::memory_order_acquire) != seen)
            {
                return WaitResult::Woken;
            }
            if (futex(word_->value, FUTEX_WAIT_BITSET, seen, nullptr) == 0)
            {
                return WaitResult::Woken;
            }
            const int error = errno;
            if (error == EAGAIN)
            {
                return WaitResult::Woken;
            }
            if (error != EINTR)
            {
                broken_.store(true, std::memory_order_release);
                return WaitResult::Failed;
            }
        }
    }

    WaitResult SharedWaitWordRef::wait(const std::uint32_t seen,
                                       const std::chrono::steady_clock::time_point deadline) noexcept
    {
        if (broken_.load(std::memory_order_acquire))
        {
            return WaitResult::Failed;
        }
        for (;;)
        {
            if (word_->value.load(std::memory_order_acquire) != seen)
            {
                return WaitResult::Woken;
            }
            if (std::chrono::steady_clock::now() >= deadline)
            {
                return WaitResult::TimedOut;
            }
            const timespec sleepUntil = monotonicDeadline(deadline);
            if (futex(word_->value, FUTEX_WAIT_BITSET, seen, &sleepUntil) == 0)
            {
                return WaitResult::Woken;
            }
            const int error = errno;
            if (error == EAGAIN)
            {
                return WaitResult::Woken;
            }
            if ((error != EINTR) && (error != ETIMEDOUT))
            {
                broken_.store(true, std::memory_order_release);
                return WaitResult::Failed;
            }
        }
    }

    bool SharedWaitWordRef::wakeOne() noexcept
    {
        if (futex(word_->value, FUTEX_WAKE_BITSET, 1U, nullptr) < 0)
        {
            broken_.store(true, std::memory_order_release);
            return false;
        }
        return true;
    }

    bool SharedWaitWordRef::wakeAll() noexcept
    {
        if (futex(word_->value, FUTEX_WAKE_BITSET, static_cast<std::uint32_t>(INT_MAX), nullptr) < 0)
        {
            broken_.store(true, std::memory_order_release);
            return false;
        }
        return true;
    }

    PeerWaitResult waitForDoorbellOrPeer(SharedWaitWordRef& doorbell, const std::uint32_t seen, os::PeerWatch& peer,
                                         const std::chrono::milliseconds period) noexcept
    {
        const WaitResult result = doorbell.wait(seen, std::chrono::steady_clock::now() + period);
        if (result == WaitResult::Failed)
        {
            return PeerWaitResult::Failed;
        }
        if (!peer.isAlive())
        {
            return PeerWaitResult::PeerDied;
        }
        return (result == WaitResult::Woken) ? PeerWaitResult::Signaled : PeerWaitResult::PeriodElapsed;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::thread
