// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Measures the round trip of SharedWaitWord wakes between two processes, in each wake mode.
//
//   mpcabi_wait_word_benchmark [--rounds <count>]
//
// The executable starts a second copy of itself, which answers every ping on one word with a pong on another word,
// and times each round trip from the first process: per round, each process wakes the other once and sleeps once.
// Linux ignores the wake mode, so both rows measure the same futex path there.

#include "support/process.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/thread/wait_word.hpp>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace
{
    using Clock = std::chrono::steady_clock;
    using mpcabi::thread::SharedWaitWordRef;
    using mpcabi::thread::WakeMode;

    constexpr std::uint32_t PingRole = 0U;
    constexpr std::uint32_t PongRole = 1U;
    constexpr std::size_t BlockBytes = 65536U;

    /// Ping value that tells the child to exit.
    constexpr std::uint32_t StopValue = 0xffffffffU;

    /// Longest wait for one step, child start-up included.
    constexpr std::chrono::seconds StepTimeout{20};

    /// Rounds run before timing starts.
    constexpr std::uint32_t WarmupRounds = 200U;

    constexpr std::uint32_t DefaultRounds = 5000U;

    struct PingPongBlock final
    {
        /// Parent to child: the round number, or StopValue.
        mpcabi::thread::SharedWaitWord ping;

        /// Child to parent: the last round answered.
        mpcabi::thread::SharedWaitWord pong;
    };

    const char* modeName(const WakeMode mode) noexcept
    {
        return (mode == WakeMode::SingleSleeper) ? "SingleSleeper" : "Broadcast";
    }

    /// Sleeps until the word of `ref` differs from `seen` or the step timeout passes; returns the value read last.
    std::uint32_t waitForChange(SharedWaitWordRef& ref, const std::uint32_t seen) noexcept
    {
        const Clock::time_point deadline = Clock::now() + StepTimeout;
        std::uint32_t value = ref.value().load(std::memory_order_acquire);
        while ((value == seen) && (ref.wait(seen, deadline) == mpcabi::thread::WaitResult::Woken))
        {
            value = ref.value().load(std::memory_order_acquire);
        }
        return value;
    }

    /// Answers every ping with a pong until the parent sends StopValue.
    int runChild(const char* const name, const WakeMode mode)
    {
        mpcabi::os::SharedMemory memory = mpcabi::os::SharedMemory::openExisting(name, BlockBytes);
        auto* const block = static_cast<PingPongBlock*>(memory.data());
        SharedWaitWordRef ping{block->ping, name, PingRole, mpcabi::thread::WaitWordSide::Opener, mode};
        SharedWaitWordRef pong{block->pong, name, PongRole, mpcabi::thread::WaitWordSide::Opener, mode};
        std::uint32_t last = 0U;
        for (;;)
        {
            const std::uint32_t value = waitForChange(ping, last);
            if (value == last)
            {
                return 3;
            }
            if (value == StopValue)
            {
                return EXIT_SUCCESS;
            }
            last = value;
            pong.value().store(value, std::memory_order_release);
            if (!pong.wakeOne())
            {
                return 4;
            }
        }
    }

    struct Result final
    {
        WakeMode mode;
        std::size_t rounds;
        double meanUs;
        double p50Us;
        double p90Us;
        double p99Us;
        double maxUs;
    };

    double percentile(const std::vector<double>& sorted, const double fraction) noexcept
    {
        if (sorted.empty())
        {
            return 0.0;
        }
        const double position = fraction * static_cast<double>(sorted.size() - 1U);
        const auto lower = static_cast<std::size_t>(position);
        const std::size_t upper = std::min(lower + 1U, sorted.size() - 1U);
        const double weight = position - static_cast<double>(lower);
        return (sorted[lower] * (1.0 - weight)) + (sorted[upper] * weight);
    }

    unsigned long currentProcessId() noexcept
    {
#if defined(_WIN32)
        return static_cast<unsigned long>(::GetCurrentProcessId());
#else
        return static_cast<unsigned long>(::getpid());
#endif
    }

    std::string selfExecutablePath(const char* const argv0)
    {
#if defined(_WIN32)
        std::array<char, 32768> buffer{};
        const DWORD length = ::GetModuleFileNameA(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if ((length > 0U) && (length < buffer.size()))
        {
            return std::string{buffer.data(), static_cast<std::size_t>(length)};
        }
#else
        std::array<char, 4096> buffer{};
        const ssize_t length = ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1U);
        if (length > 0)
        {
            return std::string{buffer.data(), static_cast<std::size_t>(length)};
        }
#endif
        return std::string{argv0};
    }

    /// Runs `rounds` timed round trips, after the warm-up, against a child process.
    Result measure(const std::string& executable, const WakeMode mode, const std::uint32_t rounds)
    {
        const std::string name =
            "mpcabi_ww_bench_" + std::to_string(currentProcessId()) + "_" + std::string{modeName(mode)};
        mpcabi::os::SharedMemory memory = mpcabi::os::SharedMemory::createNew(name, BlockBytes);
        auto* const block = static_cast<PingPongBlock*>(memory.data());
        mpcabi::thread::initializeSharedWaitWord(block->ping, 0U);
        mpcabi::thread::initializeSharedWaitWord(block->pong, 0U);
        SharedWaitWordRef ping{block->ping, name.c_str(), PingRole, mpcabi::thread::WaitWordSide::Creator, mode};
        SharedWaitWordRef pong{block->pong, name.c_str(), PongRole, mpcabi::thread::WaitWordSide::Creator, mode};
        mpcabi::test::ChildProcess child{executable, {"--child", name, modeName(mode)}};

        std::vector<double> samplesUs{};
        samplesUs.reserve(rounds);
        const std::uint32_t total = WarmupRounds + rounds;
        for (std::uint32_t round = 1U; round <= total; ++round)
        {
            const Clock::time_point before = Clock::now();
            ping.value().store(round, std::memory_order_release);
            if (!ping.wakeOne())
            {
                throw std::runtime_error{"ping wake failed"};
            }
            if (waitForChange(pong, round - 1U) != round)
            {
                throw std::runtime_error{"no pong for round " + std::to_string(round)};
            }
            const Clock::time_point after = Clock::now();
            if (round > WarmupRounds)
            {
                samplesUs.push_back(std::chrono::duration<double, std::micro>(after - before).count());
            }
        }
        ping.value().store(StopValue, std::memory_order_release);
        static_cast<void>(ping.wakeOne());
        const mpcabi::test::ProcessResult childExit = child.waitForExit(StepTimeout);
        if ((!childExit.exited) || (childExit.exitCode != EXIT_SUCCESS))
        {
            throw std::runtime_error{"child failed with exit code " + std::to_string(childExit.exitCode)};
        }

        double sumUs = 0.0;
        for (const double sample : samplesUs)
        {
            sumUs += sample;
        }
        std::sort(samplesUs.begin(), samplesUs.end());
        Result result{};
        result.mode = mode;
        result.rounds = samplesUs.size();
        result.meanUs = sumUs / static_cast<double>(samplesUs.size());
        result.p50Us = percentile(samplesUs, 0.50);
        result.p90Us = percentile(samplesUs, 0.90);
        result.p99Us = percentile(samplesUs, 0.99);
        result.maxUs = samplesUs.back();
        return result;
    }

    const char* operatingSystemName() noexcept
    {
#if defined(_WIN32)
        return "Windows";
#elif defined(__linux__)
        return "Linux";
#else
        return "unknown";
#endif
    }

    std::string compilerName()
    {
#if defined(__clang__)
        return std::string{"Clang "} + __clang_version__;
#elif defined(_MSC_VER)
        return "MSVC " + std::to_string(_MSC_FULL_VER);
#elif defined(__GNUC__)
        return std::string{"GCC "} + __VERSION__;
#else
        return "unknown";
#endif
    }

    const char* buildType() noexcept
    {
#if defined(NDEBUG)
        return "Release";
#else
        return "Debug";
#endif
    }

    int run(const int argc, char** const argv)
    {
        if ((argc == 4) && (std::strcmp(argv[1], "--child") == 0))
        {
            const WakeMode mode =
                (std::strcmp(argv[3], "SingleSleeper") == 0) ? WakeMode::SingleSleeper : WakeMode::Broadcast;
            return runChild(argv[2], mode);
        }
        std::uint32_t rounds = DefaultRounds;
        if ((argc == 3) && (std::strcmp(argv[1], "--rounds") == 0))
        {
            rounds = static_cast<std::uint32_t>(std::strtoul(argv[2], nullptr, 10));
        }
        else if (argc != 1)
        {
            std::fprintf(stderr, "usage: mpcabi_wait_word_benchmark [--rounds <count>]\n");
            return 2;
        }
        if (rounds == 0U)
        {
            std::fprintf(stderr, "--rounds needs a positive count\n");
            return 2;
        }

        const std::string executable = selfExecutablePath(argv[0]);
        std::printf("mpcabi wait word round trip between two processes, %s, %s, %s build, %u rounds after %u warm-up "
                    "rounds\n\n",
                    operatingSystemName(), compilerName().c_str(), buildType(), static_cast<unsigned int>(rounds),
                    static_cast<unsigned int>(WarmupRounds));
        std::printf("| mode          |  rounds |  mean us |   p50 us |   p90 us |   p99 us |   max us |\n");
        std::printf("|---------------|---------|----------|----------|----------|----------|----------|\n");
        for (const WakeMode mode : {WakeMode::SingleSleeper, WakeMode::Broadcast})
        {
            const Result result = measure(executable, mode, rounds);
            std::printf("| %-13s | %7zu | %8.2f | %8.2f | %8.2f | %8.2f | %8.2f |\n", modeName(result.mode),
                        result.rounds, result.meanUs, result.p50Us, result.p90Us, result.p99Us, result.maxUs);
            std::fflush(stdout);
        }
        return EXIT_SUCCESS;
    }
} // namespace

int main(int argc, char** argv)
{
    try
    {
        return run(argc, argv);
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "mpcabi_wait_word_benchmark: %s\n", error.what());
        return EXIT_FAILURE;
    }
}
