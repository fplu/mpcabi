// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Measures mpcabi calls between two processes.
//
//   mpcabi_rpc_benchmark [--quick] [--json <file>]
//
// The executable starts a second copy of itself in server mode and measures every case from the client side, so
// each number includes the full process boundary: serialization, the shared-memory links, the server dispatch and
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
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace
{
    namespace rpc = mpcabi::rpc;
    using Clock = std::chrono::steady_clock;

    // One heap segment holds the largest benchmark buffer.
    constexpr std::size_t HeapSegmentBytes = std::size_t{32U} << 20U;
    constexpr std::size_t HeapMaxSegments = 2U;
    constexpr std::size_t HeapReservedBytes = HeapSegmentBytes * HeapMaxSegments;

    using Callback = int (*)(int);
    using Noop = void (*)();
    using Add = int (*)(int, int);
    using SumStack = std::uint64_t (*)(rpc::RemoteStackAddress<unsigned char>);
    using FillStack = void (*)(rpc::RemoteStackAddress<unsigned char>, unsigned char);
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

    extern "C" std::uint64_t bench_sum_stack(const rpc::RemoteStackAddress<unsigned char> bytes)
    {
        return sumBytes(rpc::currentStackPointer(bytes), bytes.count());
    }

    extern "C" void bench_fill_stack(const rpc::RemoteStackAddress<unsigned char> bytes, const unsigned char value)
    {
        std::memset(rpc::currentStackPointer(bytes), value, bytes.count());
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

        rpc::FunctionCollection functions;
        functions.bind<Noop>("noop", &bench_noop);
        functions.bind<Add>("add", &bench_add);
        functions.bind<SumStack>("sum_stack", &bench_sum_stack);
        functions.bind<FillStack>("fill_stack", &bench_fill_stack);
        functions.bind<HeapAllocate>("heap_allocate", &bench_heap_allocate);
        functions.bind<HeapFree>("heap_free", &bench_heap_free);
        functions.bind<SumHeap>("sum_heap", &bench_sum_heap);
        functions.bind<CallBack>("call_back", &bench_call_back);
        functions.bind<Shutdown>("shutdown", &bench_shutdown);

        rpc::ServerOptions options{};
        options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<Callback, 1U>{"bench.Callback"}};
        // The stack size that benchmarks/README.md states.
        options.stackBytes = 65536U;
        rpc::Server server{endpoint, functions, options};
        while (!gStopRequested.load(std::memory_order_acquire))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        server.requestStop();
        server.run();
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

    // The row of `samplesUs`, each the mean of `batch` calls, measured in `totalSeconds`.
    Result summarize(const std::string& name, std::vector<double> samplesUs, const std::size_t batch,
                     const std::size_t bytesPerCall, const double totalSeconds)
    {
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

        return summarize(name, std::move(samplesUs), batch, bytesPerCall,
                         std::chrono::duration<double>(now - start).count());
    }

    // Times the first call of `call` on each of a series of new threads: the setup of the thread's link plus the call.
    // Starting and joining the threads stays outside the samples.
    template <typename TCall>
    Result measureFirstCalls(const std::string& name, const Budget& budget, TCall&& call)
    {
        const auto firstCallUs = [&call]()
        {
            double sampleUs = 0.0;
            std::thread thread{[&call, &sampleUs]()
                               {
                                   const Clock::time_point before = Clock::now();
                                   call();
                                   sampleUs = std::chrono::duration<double, std::micro>(Clock::now() - before).count();
                               }};
            thread.join();
            return sampleUs;
        };
        const Clock::time_point warmupEnd = Clock::now() + (budget.duration / 10);
        for (std::size_t warmupCalls = 0U; (warmupCalls < 3U) || (Clock::now() < warmupEnd); ++warmupCalls)
        {
            static_cast<void>(firstCallUs());
        }

        std::vector<double> samplesUs{};
        double sumUs = 0.0;
        const Clock::time_point end = Clock::now() + budget.duration;
        while ((samplesUs.size() < budget.minSamples) ||
               ((Clock::now() < end) && (samplesUs.size() < budget.maxSamples)))
        {
            samplesUs.push_back(firstCallUs());
            sumUs += samplesUs.back();
        }
        return summarize(name, std::move(samplesUs), 1U, 0U, sumUs / 1.0e6);
    }

    // Runs `work(window)` on `threads` threads at once; each returns the calls it made. The row has the calls per
    // second of all threads together, from before the first thread starts to after the last one ends.
    template <typename TWork>
    Result measureParallel(const std::string& name, const unsigned threads, const std::chrono::milliseconds window,
                           TWork&& work)
    {
        std::atomic<std::uint64_t> total{0U};
        std::vector<std::thread> workers{};
        workers.reserve(threads);
        const Clock::time_point start = Clock::now();
        for (unsigned index = 0U; index < threads; ++index)
        {
            workers.emplace_back([&]() { total.fetch_add(work(window), std::memory_order_relaxed); });
        }
        for (std::thread& worker : workers)
        {
            worker.join();
        }
        const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
        Result result{};
        result.name = name;
        result.calls = static_cast<std::size_t>(total.load());
        result.callsPerSecond = static_cast<double>(result.calls) / seconds;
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

    std::uint64_t remoteSumStack(rpc::Client& client, const std::vector<unsigned char>& buffer)
    {
        rpc::ManualCall<std::uint64_t> call{client, "sum_stack"};
        return call.invoke(call.pushArray(buffer.data(), buffer.size()));
    }

    void remoteFillStack(rpc::Client& client, std::vector<unsigned char>& buffer, const unsigned char value)
    {
        rpc::ManualCall<void> call{client, "fill_stack"};
        call.invoke(call.pushOutput(buffer.data(), buffer.size()), value);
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
            std::printf("| %-34s | %10zu | %10.2f | %10.2f | %10.2f | %10.2f | %12.0f | %10s |\n", result.name.c_str(),
                        result.calls, result.meanUs, result.p50Us, result.p90Us, result.p99Us, result.callsPerSecond,
                        throughput);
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
            std::snprintf(
                line, sizeof(line),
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

        const Budget latency{quick ? std::chrono::milliseconds{150} : std::chrono::milliseconds{1500}, 20U, 1000000U};
        const Budget slow{quick ? std::chrono::milliseconds{150} : std::chrono::milliseconds{1500}, 5U, 100000U};

        std::printf("mpcabi %s, %s, %s, %s build, %u hardware threads\n\n", MPCABI_VERSION_STRING,
                    operatingSystemName(), compilerName().c_str(), buildType(), std::thread::hardware_concurrency());

        std::vector<Result> results{};
        {
            // connect waits for the server, which creates the heap before its Server.
            rpc::Client client = rpc::connect(endpoint.c_str());
            const mpcabi::heap::ClientHeap heap{heapName.c_str()};

            const Noop noop = client.get<Noop>("noop");
            const Add add = client.get<Add>("add");
            const HeapAllocate heapAllocate = client.get<HeapAllocate>("heap_allocate");
            const HeapFree heapFree = client.get<HeapFree>("heap_free");
            const SumHeap sumHeap = client.get<SumHeap>("sum_heap");
            const CallBack callBack = client.get<CallBack>("call_back");

            Add volatile directAdd = &bench_add;
            int sink = 0;
            results.push_back(
                measure("in-process call (reference)", latency, 1000U, 0U, [&]() { sink += directAdd(sink, 1); }));
            results.push_back(measure("noop()", latency, 1U, 0U, [&]() { noop(); }));
            results.push_back(measure("add(int, int)", latency, 1U, 0U, [&]() { sink = add(sink, 1); }));

            for (const std::size_t bytes :
                 {std::size_t{64U}, std::size_t{1024U}, std::size_t{16384U}, std::size_t{32768U}})
            {
                std::vector<unsigned char> buffer(bytes, static_cast<unsigned char>(1U));
                results.push_back(measure("copy in " + formatBytes(bytes), latency, 1U, bytes,
                                          [&]() { sink += static_cast<int>(remoteSumStack(client, buffer) & 1U); }));
            }
            for (const std::size_t bytes :
                 {std::size_t{64U}, std::size_t{1024U}, std::size_t{16384U}, std::size_t{32768U}})
            {
                std::vector<unsigned char> buffer(bytes, static_cast<unsigned char>(0U));
                results.push_back(measure("copy out " + formatBytes(bytes), latency, 1U, bytes,
                                          [&]() { remoteFillStack(client, buffer, static_cast<unsigned char>(7U)); }));
            }
            for (const std::size_t bytes :
                 {std::size_t{4096U}, std::size_t{65536U}, std::size_t{1U} << 20U, std::size_t{16U} << 20U})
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

            rpc::CallbackGuard<Callback> callback = client.registerCallbackWithGuard<Callback>(
                "bench.Callback", [](rpc::CallbackCall&, const int value) { return value + 1; });
            const Callback callbackPointer = callback.get();
            results.push_back(measure("call + nested callback", latency, 1U, 0U,
                                      [&]() { sink = callBack(callbackPointer, sink) & 0xFF; }));
            callback.reset();

            results.push_back(measure("connect + disconnect", slow, 1U, 0U,
                                      [&]()
                                      {
                                          const rpc::Client extra = rpc::connect(endpoint.c_str());
                                          static_cast<void>(extra);
                                      }));

            for (const unsigned threads : {1U, 2U, 4U, 8U})
            {
                // Each thread calls through a connection of its own.
                results.push_back(measureParallel(std::to_string(threads) + " sessions in parallel, add()", threads,
                                                  latency.duration,
                                                  [&](const std::chrono::milliseconds window)
                                                  {
                                                      rpc::Client own = rpc::connect(endpoint.c_str());
                                                      const Add ownAdd = own.get<Add>("add");
                                                      std::uint64_t calls = 0U;
                                                      int value = 0;
                                                      const Clock::time_point stop = Clock::now() + window;
                                                      while (Clock::now() < stop)
                                                      {
                                                          value = ownAdd(value, 1);
                                                          ++calls;
                                                      }
                                                      return calls;
                                                  }));
            }
            for (const unsigned threads : {1U, 2U, 4U, 8U})
            {
                // Every thread calls through the function pointer of the one Client; each gets a link and a server
                // thread.
                results.push_back(measureParallel(std::to_string(threads) + " threads on one connection, add()",
                                                  threads, latency.duration,
                                                  [&](const std::chrono::milliseconds window)
                                                  {
                                                      std::uint64_t calls = 0U;
                                                      int value = 0;
                                                      const Clock::time_point stop = Clock::now() + window;
                                                      while (Clock::now() < stop)
                                                      {
                                                          value = add(value, 1);
                                                          ++calls;
                                                      }
                                                      return calls;
                                                  }));
            }
            results.push_back(measureFirstCalls("first call on a new thread", slow, [&]() { sink = add(sink, 1); }));

            const Shutdown shutdown = client.get<Shutdown>("shutdown");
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
