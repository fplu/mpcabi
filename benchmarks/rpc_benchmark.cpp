// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Measures mpcabi calls between two processes.
//
//   mpcabi_rpc_benchmark [--quick] [--json <file>]
//
// The executable starts a second copy of itself in server mode and measures every case from the client side, so
// each number includes the full process boundary: serialization, the shared-memory queues, the server dispatch and
// the reply.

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
#include <fstream>
#include <memory>
#include <mpcabi/heap.hpp>
#include <mpcabi/rpc.hpp>
#include <mpcabi/version.hpp>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace
{
    using Rpc = mpcabi::Rpc;
    using Clock = std::chrono::steady_clock;

    // One heap segment holds the largest benchmark buffer.
    constexpr std::size_t HeapSegmentBytes = std::size_t{32U} << 20U;
    constexpr std::size_t HeapMaxSegments = 2U;
    constexpr std::size_t HeapReservedBytes = HeapSegmentBytes * HeapMaxSegments;

    using Callback = int (*)(int);
    using Noop = void (*)();
    using Add = int (*)(int, int);
    using SumStack = std::uint64_t (*)(mpcabi::RemoteStackAddress<unsigned char>);
    using FillStack = void (*)(mpcabi::RemoteStackAddress<unsigned char>, unsigned char);
    using HeapAllocate = unsigned char* (*)(std::size_t);
    using HeapFree = void (*)(unsigned char*);
    using SumHeap = std::uint64_t (*)(const unsigned char*, std::size_t);
    using CallBack = int (*)(Callback, int);
    using Shutdown = void (*)();

    std::atomic<bool> gStopRequested{false};
    mpcabi::heap::ServerHeap* gServerHeap = nullptr;

    std::uint64_t sumBytes(const unsigned char* const data, const std::size_t count) noexcept
    {
        std::uint64_t sum = 0U;
        for (std::size_t index = 0U; index < count; ++index)
        {
            sum += data[index];
        }
        return sum;
    }

    extern "C" void bench_noop() noexcept {}

    extern "C" int bench_add(const int left, const int right) noexcept
    {
        return left + right;
    }

    extern "C" std::uint64_t bench_sum_stack(const mpcabi::RemoteStackAddress<unsigned char> bytes)
    {
        return sumBytes(mpcabi::currentStackPointer(bytes), bytes.count());
    }

    extern "C" void bench_fill_stack(const mpcabi::RemoteStackAddress<unsigned char> bytes, const unsigned char value)
    {
        std::memset(mpcabi::currentStackPointer(bytes), value, bytes.count());
    }

    extern "C" unsigned char* bench_heap_allocate(const std::size_t bytes)
    {
        return (gServerHeap != nullptr) ? static_cast<unsigned char*>(gServerHeap->malloc(bytes)) : nullptr;
    }

    extern "C" void bench_heap_free(unsigned char* const pointer) noexcept
    {
        if (gServerHeap != nullptr)
        {
            gServerHeap->free(pointer);
        }
    }

    extern "C" std::uint64_t bench_sum_heap(const unsigned char* const data, const std::size_t count) noexcept
    {
        return sumBytes(data, count);
    }

    extern "C" int bench_call_back(const Callback callback, const int value) noexcept
    {
        return (callback != nullptr) ? callback(value) : -1;
    }

    extern "C" void bench_shutdown() noexcept
    {
        gStopRequested.store(true, std::memory_order_release);
    }

    int runServer(const char* const endpoint, const char* const heapName)
    {
        mpcabi::heap::ServerHeap heap{heapName, HeapReservedBytes, HeapSegmentBytes, HeapMaxSegments};
        gServerHeap = &heap;

        Rpc::FunctionCollection functions{};
        functions.bind<Noop>("noop", &bench_noop);
        functions.bind<Add>("add", &bench_add);
        functions.bind<SumStack>("sum_stack", &bench_sum_stack);
        functions.bind<FillStack>("fill_stack", &bench_fill_stack);
        functions.bind<HeapAllocate>("heap_allocate", &bench_heap_allocate);
        functions.bind<HeapFree>("heap_free", &bench_heap_free);
        functions.bind<SumHeap>("sum_heap", &bench_sum_heap);
        functions.bind<CallBack>("call_back", &bench_call_back);
        functions.bind<Shutdown>("shutdown", &bench_shutdown);

        mpcabi::CallbackStubs callbacks{mpcabi::CallbackStubSet<Callback, 4U>{"bench.Callback"}};
        Rpc::Server server{endpoint, functions, callbacks, mpcabi::StackBytes{mpcabi::MaxStackBytes},
                           mpcabi::QueueCapacity{mpcabi::MaxQueueMessageCount}};
        while (!gStopRequested.load(std::memory_order_acquire))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        server.requestStop();
        gServerHeap = nullptr;
        return EXIT_SUCCESS;
    }

    // ---------------------------------------------------------------------------------------------------------
    // Measurement

    struct Budget final
    {
        std::chrono::milliseconds duration;
        std::size_t minSamples;
        std::size_t maxSamples;
    };

    struct Result final
    {
        std::string name;
        std::size_t calls;
        double meanUs;
        double p50Us;
        double p90Us;
        double p99Us;
        double callsPerSecond;
        double megabytesPerSecond;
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

    // Times `batch` calls per sample. Batching keeps clock overhead out of sub-microsecond cases.
    template <typename TCall>
    Result measure(const std::string& name, const Budget& budget, const std::size_t batch,
                   const std::size_t bytesPerCall, TCall&& call)
    {
        const Clock::time_point warmupEnd = Clock::now() + (budget.duration / 10);
        std::size_t warmupCalls = 0U;
        while ((warmupCalls < 3U) || (Clock::now() < warmupEnd))
        {
            call();
            ++warmupCalls;
        }

        std::vector<double> samplesUs{};
        samplesUs.reserve(std::min<std::size_t>(budget.maxSamples, 1U << 20U));
        const Clock::time_point start = Clock::now();
        const Clock::time_point end = start + budget.duration;
        Clock::time_point now = start;
        while ((samplesUs.size() < budget.minSamples) || ((now < end) && (samplesUs.size() < budget.maxSamples)))
        {
            const Clock::time_point before = Clock::now();
            for (std::size_t index = 0U; index < batch; ++index)
            {
                call();
            }
            now = Clock::now();
            samplesUs.push_back(std::chrono::duration<double, std::micro>(now - before).count() /
                                static_cast<double>(batch));
        }

        const double totalSeconds = std::chrono::duration<double>(now - start).count();
        const std::size_t calls = samplesUs.size() * batch;
        double sumUs = 0.0;
        for (const double sample : samplesUs)
        {
            sumUs += sample;
        }
        std::sort(samplesUs.begin(), samplesUs.end());

        Result result{};
        result.name = name;
        result.calls = calls;
        result.meanUs = sumUs / static_cast<double>(samplesUs.size());
        result.p50Us = percentile(samplesUs, 0.50);
        result.p90Us = percentile(samplesUs, 0.90);
        result.p99Us = percentile(samplesUs, 0.99);
        result.callsPerSecond = static_cast<double>(calls) / totalSeconds;
        result.megabytesPerSecond =
            (static_cast<double>(bytesPerCall) * static_cast<double>(calls)) / (totalSeconds * 1.0e6);
        return result;
    }

    // ---------------------------------------------------------------------------------------------------------
    // Client

    std::string selfExecutablePath(const char* const argv0)
    {
#if defined(_WIN32)
        std::array<char, 32768> buffer{};
        const DWORD length = GetModuleFileNameA(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if ((length > 0U) && (length < buffer.size()))
        {
            return std::string{buffer.data(), static_cast<std::size_t>(length)};
        }
#else
        std::array<char, 4096> buffer{};
        const ssize_t length = readlink("/proc/self/exe", buffer.data(), buffer.size() - 1U);
        if (length > 0)
        {
            return std::string{buffer.data(), static_cast<std::size_t>(length)};
        }
#endif
        return std::string{argv0};
    }

    unsigned long currentProcessId() noexcept
    {
#if defined(_WIN32)
        return static_cast<unsigned long>(GetCurrentProcessId());
#else
        return static_cast<unsigned long>(getpid());
#endif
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

    template <typename TOpen>
    auto retryUntil(const std::chrono::seconds timeout, TOpen&& open) -> decltype(open())
    {
        const Clock::time_point deadline = Clock::now() + timeout;
        for (;;)
        {
            try
            {
                return open();
            }
            catch (const std::exception&)
            {
                if (Clock::now() >= deadline)
                {
                    throw;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{10});
            }
        }
    }

    std::uint64_t remoteSumStack(Rpc::Remote& remote, const std::vector<unsigned char>& buffer)
    {
        mpcabi::ManualCall<std::uint64_t> call{remote.runtime(), "sum_stack"};
        const mpcabi::RemoteStackAddress<unsigned char> bytes = call.push(buffer.data(), buffer.size());
        return call.invoke(bytes);
    }

    void remoteFillStack(Rpc::Remote& remote, std::vector<unsigned char>& buffer, const unsigned char value)
    {
        mpcabi::ManualCall<void> call{remote.runtime(), "fill_stack"};
        const mpcabi::RemoteStackAddress<unsigned char> bytes = call.pushUninitialized<unsigned char>(buffer.size());
        const mpcabi::StackBlock block{bytes.offset(), buffer.size()};
        call.writer().copyBackOnReturn(buffer.data(), block, buffer.size());
        call.invoke(bytes, value);
    }

    std::string formatBytes(const std::size_t bytes)
    {
        if ((bytes >= (1U << 20U)) && ((bytes % (1U << 20U)) == 0U))
        {
            return std::to_string(bytes >> 20U) + " MiB";
        }
        if ((bytes >= 1024U) && ((bytes % 1024U) == 0U))
        {
            return std::to_string(bytes >> 10U) + " KiB";
        }
        return std::to_string(bytes) + " B";
    }

    void printTable(const std::vector<Result>& results)
    {
        std::printf("| %-34s | %10s | %10s | %10s | %10s | %10s | %12s | %10s |\n", "case", "calls", "mean us",
                    "p50 us", "p90 us", "p99 us", "calls/s", "MB/s");
        std::printf("|%s|%s|%s|%s|%s|%s|%s|%s|\n", std::string(36, '-').c_str(), std::string(12, '-').c_str(),
                    std::string(12, '-').c_str(), std::string(12, '-').c_str(), std::string(12, '-').c_str(),
                    std::string(12, '-').c_str(), std::string(14, '-').c_str(), std::string(12, '-').c_str());
        for (const Result& result : results)
        {
            char throughput[32] = "";
            if (result.megabytesPerSecond > 0.0)
            {
                std::snprintf(throughput, sizeof(throughput), "%.1f", result.megabytesPerSecond);
            }
            std::printf("| %-34s | %10zu | %10.2f | %10.2f | %10.2f | %10.2f | %12.0f | %10s |\n",
                        result.name.c_str(), result.calls, result.meanUs, result.p50Us, result.p90Us, result.p99Us,
                        result.callsPerSecond, throughput);
        }
    }

    bool writeJson(const char* const path, const std::vector<Result>& results)
    {
        std::ofstream file{path};
        if (!file)
        {
            return false;
        }
        file << "{\n  \"mpcabi\": \"" << MPCABI_VERSION_STRING << "\",\n  \"os\": \"" << operatingSystemName()
             << "\",\n  \"compiler\": \"" << compilerName() << "\",\n  \"build\": \"" << buildType()
             << "\",\n  \"hardware_threads\": " << std::thread::hardware_concurrency() << ",\n  \"results\": [\n";
        for (std::size_t index = 0U; index < results.size(); ++index)
        {
            const Result& result = results[index];
            char line[512];
            std::snprintf(line, sizeof(line),
                          "    {\"case\": \"%s\", \"calls\": %zu, \"mean_us\": %.3f, \"p50_us\": %.3f, "
                          "\"p90_us\": %.3f, \"p99_us\": %.3f, \"calls_per_second\": %.1f, \"mb_per_second\": %.1f}%s\n",
                          result.name.c_str(), result.calls, result.meanUs, result.p50Us, result.p90Us, result.p99Us,
                          result.callsPerSecond, result.megabytesPerSecond, (index + 1U < results.size()) ? "," : "");
            file << line;
        }
        file << "  ]\n}\n";
        return static_cast<bool>(file);
    }

    int runClient(const std::string& self, const bool quick, const char* const jsonPath)
    {
        const std::string suffix = std::to_string(currentProcessId());
        const std::string endpoint = "mpcabi-bench-" + suffix;
        const std::string heapName = "mpcabi-bench-" + suffix + "-heap";
        mpcabi::test::ChildProcess server{self, {"--server", endpoint, heapName}};

        const Budget latency{quick ? std::chrono::milliseconds{150} : std::chrono::milliseconds{1500}, 20U,
                             1000000U};
        const Budget slow{quick ? std::chrono::milliseconds{150} : std::chrono::milliseconds{1500}, 5U, 100000U};

        std::printf("mpcabi %s, %s, %s, %s build, %u hardware threads\n\n", MPCABI_VERSION_STRING,
                    operatingSystemName(), compilerName().c_str(), buildType(), std::thread::hardware_concurrency());

        std::vector<Result> results{};
        {
            Rpc::Remote remote =
                retryUntil(std::chrono::seconds{10}, [&]() { return Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{}); });
            mpcabi::heap::ClientHeap heap =
                retryUntil(std::chrono::seconds{10}, [&]() { return mpcabi::heap::ClientHeap{heapName.c_str()}; });

            const Noop noop = remote.get<Noop>("noop");
            const Add add = remote.get<Add>("add");
            const HeapAllocate heapAllocate = remote.get<HeapAllocate>("heap_allocate");
            const HeapFree heapFree = remote.get<HeapFree>("heap_free");
            const SumHeap sumHeap = remote.get<SumHeap>("sum_heap");
            const CallBack callBack = remote.get<CallBack>("call_back");

            Add volatile directAdd = &bench_add;
            int sink = 0;
            results.push_back(measure("in-process call (reference)", latency, 1000U, 0U,
                                      [&]() { sink += directAdd(sink, 1); }));
            results.push_back(measure("noop()", latency, 1U, 0U, [&]() { noop(); }));
            results.push_back(measure("add(int, int)", latency, 1U, 0U, [&]() { sink = add(sink, 1); }));

            for (const std::size_t bytes : {std::size_t{64U}, std::size_t{1024U}, std::size_t{16384U},
                                            std::size_t{32768U}})
            {
                std::vector<unsigned char> buffer(bytes, static_cast<unsigned char>(1U));
                results.push_back(measure("copy in " + formatBytes(bytes), latency, 1U, bytes,
                                          [&]() { sink += static_cast<int>(remoteSumStack(remote, buffer) & 1U); }));
            }
            for (const std::size_t bytes : {std::size_t{64U}, std::size_t{1024U}, std::size_t{16384U},
                                            std::size_t{32768U}})
            {
                std::vector<unsigned char> buffer(bytes, static_cast<unsigned char>(0U));
                results.push_back(measure("copy out " + formatBytes(bytes), latency, 1U, bytes,
                                          [&]() { remoteFillStack(remote, buffer, static_cast<unsigned char>(7U)); }));
            }
            for (const std::size_t bytes : {std::size_t{4096U}, std::size_t{65536U}, std::size_t{1U} << 20U,
                                            std::size_t{16U} << 20U})
            {
                unsigned char* const shared = heapAllocate(bytes);
                if (shared == nullptr)
                {
                    std::fprintf(stderr, "heap allocation of %zu bytes failed\n", bytes);
                    return EXIT_FAILURE;
                }
                std::memset(shared, 1, bytes);
                std::vector<unsigned char> local(bytes, static_cast<unsigned char>(1U));
                results.push_back(measure("in-process sum " + formatBytes(bytes) + " (reference)", slow, 1U, bytes,
                                          [&]() { sink += static_cast<int>(sumBytes(local.data(), bytes) & 1U); }));
                results.push_back(measure("shared heap " + formatBytes(bytes), slow, 1U, bytes,
                                          [&]() { sink += static_cast<int>(sumHeap(shared, bytes) & 1U); }));
                heapFree(shared);
            }

            auto callback = remote.registerCallbackWithGuard<Callback>(
                "bench.Callback", [](mpcabi::CallbackCall& call, const int value) noexcept
                {
                    static_cast<void>(call);
                    return value + 1;
                });
            const Callback callbackPointer = callback.get();
            results.push_back(measure("call + nested callback", latency, 1U, 0U,
                                      [&]() { sink = callBack(callbackPointer, sink) & 0xFF; }));
            callback.reset();

            results.push_back(measure("connect + disconnect", slow, 1U, 0U,
                                      [&]()
                                      {
                                          Rpc::Remote extra = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
                                          static_cast<void>(extra);
                                      }));

            for (const unsigned threads : {1U, 2U, 4U, 8U})
            {
                const std::chrono::milliseconds window = latency.duration;
                std::atomic<std::uint64_t> total{0U};
                std::vector<std::thread> workers{};
                const Clock::time_point start = Clock::now();
                for (unsigned index = 0U; index < threads; ++index)
                {
                    // Each thread uses its own connection. ManualCall is used instead of get<Add>() because the
                    // get<>() trampoline is shared by every Remote with the same signature in this version.
                    workers.emplace_back(
                        [&]()
                        {
                            Rpc::Remote own = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
                            std::uint64_t calls = 0U;
                            int value = 0;
                            const Clock::time_point stop = Clock::now() + window;
                            while (Clock::now() < stop)
                            {
                                mpcabi::ManualCall<int> call{own.runtime(), "add"};
                                value = call.invoke(value, 1);
                                ++calls;
                            }
                            total.fetch_add(calls, std::memory_order_relaxed);
                        });
                }
                for (std::thread& worker : workers)
                {
                    worker.join();
                }
                const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
                Result result{};
                result.name = std::to_string(threads) + " sessions in parallel, add()";
                result.calls = static_cast<std::size_t>(total.load());
                result.callsPerSecond = static_cast<double>(result.calls) / seconds;
                results.push_back(result);
            }

            const Shutdown shutdown = remote.get<Shutdown>("shutdown");
            shutdown();
            if (sink == 42)
            {
                std::printf(" ");
            }
        }

        const mpcabi::test::ProcessResult exit = server.waitForExit(std::chrono::seconds{10});
        if (!exit.exited)
        {
            server.terminate();
        }

        printTable(results);
        if ((jsonPath != nullptr) && !writeJson(jsonPath, results))
        {
            std::fprintf(stderr, "cannot write %s\n", jsonPath);
            return EXIT_FAILURE;
        }
        return (exit.exited && (exit.exitCode == 0)) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
} // namespace

int main(const int argc, char** const argv)
{
    try
    {
        if ((argc == 4) && (std::strcmp(argv[1], "--server") == 0))
        {
            return runServer(argv[2], argv[3]);
        }
        bool quick = false;
        const char* jsonPath = nullptr;
        for (int index = 1; index < argc; ++index)
        {
            if (std::strcmp(argv[index], "--quick") == 0)
            {
                quick = true;
            }
            else if ((std::strcmp(argv[index], "--json") == 0) && ((index + 1) < argc))
            {
                jsonPath = argv[index + 1];
                ++index;
            }
            else
            {
                std::fprintf(stderr, "usage: mpcabi_rpc_benchmark [--quick] [--json <file>]\n");
                return EXIT_FAILURE;
            }
        }
        return runClient(selfExecutablePath(argv[0]), quick, jsonPath);
    }
    catch (const std::exception& exception)
    {
        std::fprintf(stderr, "benchmark failed: %s\n", exception.what());
        return EXIT_FAILURE;
    }
}
