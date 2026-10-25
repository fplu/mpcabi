// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Threads of the rpc API: each client thread keeps a server thread of its own until it releases its
// link or ends, the link limit per connection, the ThreadOptions hooks, and first uses and closes from 8 threads.

#include "support/transport_harness.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <set>
#include <string>

namespace
{
    namespace rpc = mpcabi::rpc;
    using mpcabi::LastErrorCode;
    using mpcabi::test::expectFailure;
    using mpcabi::test::ThrewRpcError;
    using mpcabi::test::ThrewTransportError;
    using mpcabi::test::thrownBy;

    /// Process-unique number of the calling thread, never reused.
    std::uint64_t threadNumber()
    {
        static std::atomic<std::uint64_t> next{1U};
        thread_local const std::uint64_t number = next.fetch_add(1U);
        return number;
    }

    /// The server thread that ran a call of seat(), and how many calls it ran.
    struct Seat final
    {
        std::uint64_t thread;
        std::uint32_t served;
    };

    using SeatFunction = Seat (*)();

    Seat seat()
    {
        thread_local std::uint32_t served = 0U;
        ++served;
        return Seat{threadNumber(), served};
    }

    thread_local bool tStartedByHook = false;

    std::uint32_t startedByHook()
    {
        return tStartedByHook ? 1U : 0U;
    }

    struct HookToken final
    {
        std::int32_t value;
    };

    using OnHook = std::uint32_t (*)(HookToken);

    struct FirstToken final
    {
        std::int32_t value;
    };

    struct SecondToken final
    {
        std::int32_t value;
    };

    using OnFirst = std::int32_t (*)(FirstToken);
    using OnSecond = std::int32_t (*)(SecondToken);

    std::int32_t addOne(const std::int32_t value)
    {
        return value + 1;
    }

    std::int32_t fireFirst(const OnFirst callback, const std::int32_t value)
    {
        return callback(FirstToken{value});
    }

    std::int32_t fireSecond(const OnSecond callback, const std::int32_t value)
    {
        return callback(SecondToken{value});
    }

    /// The callback keepHook() kept, for a thread of the server to call. Atomic, because the call that keeps it orders
    /// the store before the test's threads only through two mappings of the connection's shared memory, which
    /// ThreadSanitizer cannot relate.
    std::atomic<OnHook> gKeptHook{nullptr};

    void keepHook(const OnHook callback)
    {
        gKeptHook.store(callback);
    }

    /// What the ThreadOptions hooks of a test count.
    struct HookCounts final
    {
        std::atomic<int> starts{0};
        std::atomic<int> exits{0};
    };

    void countStart(void* const user) noexcept
    {
        tStartedByHook = true;
        static_cast<HookCounts*>(user)->starts.fetch_add(1);
    }

    void countExit(void* const user) noexcept
    {
        static_cast<HookCounts*>(user)->exits.fetch_add(1);
    }

    /// A Server of seat() and startedByHook() on a new endpoint whose name starts with `prefix`.
    struct ThreadServer final
    {
        explicit ThreadServer(const char* const prefix, const rpc::ServerOptions& options = {})
            : endpoint{mpcabi::test::uniqueEndpoint(prefix)}, server{endpoint.c_str(), functions(), options}
        {
        }

        static rpc::FunctionCollection functions()
        {
            rpc::FunctionCollection result;
            result.bind("seat", &seat);
            result.bind("startedByHook", &startedByHook);
            result.bind("keepHook", &keepHook);
            result.bind("addOne", &addOne);
            result.bind("fireFirst", &fireFirst);
            result.bind("fireSecond", &fireSecond);
            return result;
        }

        bool responderThreadsEnd() const
        {
            return mpcabi::test::waitUntil([this] { return server.stats().responderThreads == 0U; },
                                           std::chrono::seconds{5});
        }

        std::string endpoint;
        rpc::Server server;
    };
} // namespace

TEST(RpcThreads, EachClientThreadKeepsAServerThreadOfItsOwn)
{
    constexpr std::size_t threadCount = 4U;
    constexpr std::size_t callCount = 5U;
    const ThreadServer server{"thseats"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const SeatFunction remoteSeat = client.get<SeatFunction>("seat");
    std::array<std::array<Seat, callCount>, threadCount> seats{};
    {
        mpcabi::test::ThreadGroup group;
        mpcabi::test::StartBarrier barrier{threadCount};
        for (std::size_t worker = 0U; worker < threadCount; ++worker)
        {
            group.spawn(
                [remoteSeat, &barrier, &seats, worker]
                {
                    barrier.arriveAndWait();
                    for (Seat& taken : seats[worker])
                    {
                        taken = remoteSeat();
                    }
                });
        }
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    std::set<std::uint64_t> serverThreads;
    for (const std::array<Seat, callCount>& calls : seats)
    {
        for (std::size_t call = 0U; call < callCount; ++call)
        {
            EXPECT_EQ(calls[call].thread, calls[0].thread);
            EXPECT_EQ(calls[call].served, static_cast<std::uint32_t>(call + 1U));
        }
        serverThreads.insert(calls[0].thread);
    }
    EXPECT_EQ(serverThreads.size(), threadCount);
    // The client threads ended, and so do the server threads that served them.
    EXPECT_TRUE(server.responderThreadsEnd());
}

TEST(RpcThreads, ReleasedThreadGetsANewServerThread)
{
    const ThreadServer server{"threlease"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const SeatFunction remoteSeat = client.get<SeatFunction>("seat");
    const Seat first = remoteSeat();
    const Seat second = remoteSeat();
    EXPECT_EQ(second.thread, first.thread);
    EXPECT_EQ(second.served, 2U);
    client.releaseCurrentThread();
    const Seat third = remoteSeat();
    EXPECT_TRUE(third.thread != first.thread);
    EXPECT_EQ(third.served, 1U);
}

TEST(RpcThreads, LinkLimitHoldsUntilAThreadReleasesItsLink)
{
    rpc::ServerOptions options{};
    options.maxLinksPerConnection = 2U;
    const ThreadServer server{"thlimit", options};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const SeatFunction remoteSeat = client.get<SeatFunction>("seat");
    mpcabi::test::Gate held;
    mpcabi::test::Gate done;
    std::atomic<bool> released{false};
    mpcabi::test::Thrown refused{};
    bool admitted = false;
    {
        mpcabi::test::ThreadGroup group;
        const mpcabi::test::OpenOnExit openDone{done};
        const mpcabi::test::OpenOnExit openHeld{held};
        for (int holder = 0; holder < 2; ++holder)
        {
            group.spawn(
                [&client, &held, &done, &released, remoteSeat, holder]
                {
                    static_cast<void>(remoteSeat());
                    static_cast<void>(held.pass());
                    if (holder == 0)
                    {
                        client.releaseCurrentThread();
                        released.store(true);
                    }
                    static_cast<void>(done.pass());
                });
        }
        EXPECT_TRUE(held.waitForArrivals(2, std::chrono::seconds{5}));
        refused = thrownBy([remoteSeat] { static_cast<void>(remoteSeat()); });
        held.open();
        // The server frees the released link's request slot once its server thread ended.
        admitted = mpcabi::test::waitUntil(
            [&released, remoteSeat]
            {
                return released.load() &&
                       (thrownBy([remoteSeat] { static_cast<void>(remoteSeat()); }).kind == mpcabi::test::ThrewNothing);
            },
            std::chrono::seconds{5});
        done.open();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    expectFailure(refused, ThrewRpcError, LastErrorCode::Exhausted, {"ServerOptions::maxLinksPerConnection"},
                  "a third thread beyond the link limit");
    EXPECT_TRUE(admitted);
    mpcabi::clearLastError();
}

TEST(RpcThreads, ThreadOptionsHooksRunOnServerThreads)
{
    HookCounts counts;
    rpc::ServerOptions options{};
    options.threadOptions.onStart = &countStart;
    options.threadOptions.onExit = &countExit;
    options.threadOptions.user = &counts;
    {
        const ThreadServer server{"thhooks", options};
        rpc::Client client = rpc::connect(server.endpoint.c_str());
        EXPECT_EQ(client.get<std::uint32_t (*)()>("startedByHook")(), 1U);
    }
    // The Server joined its accept thread, the connection's watcher and the server thread of the call.
    EXPECT_TRUE(counts.starts.load() >= 3);
    EXPECT_EQ(counts.exits.load(), counts.starts.load());
}

TEST(RpcThreads, ThreadOptionsHooksRunOnCallbackThreads)
{
    HookCounts counts;
    rpc::ConnectOptions connectOptions{};
    connectOptions.threadOptions.onStart = &countStart;
    connectOptions.threadOptions.onExit = &countExit;
    connectOptions.threadOptions.user = &counts;
    rpc::ServerOptions serverOptions{};
    serverOptions.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnHook, 1U>{"OnHook"}};
    const ThreadServer server{"thcbhooks", serverOptions};
    std::uint32_t started = 0U;
    {
        rpc::Client client = rpc::connect(server.endpoint.c_str(), connectOptions);
        client.get<void (*)(OnHook)>("keepHook")(client.registerCallback<OnHook>(
            "OnHook", [](rpc::CallbackCall&, HookToken) { return tStartedByHook ? 1U : 0U; }));
        // A thread of the server calls the client back, so the handler runs on a callback thread of the Client.
        mpcabi::test::ThreadGroup group;
        group.spawn([&started] { started = gKeptHook.load()(HookToken{0}); });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(started, 1U);
    // The Client joined its watcher and the callback thread.
    EXPECT_TRUE(counts.starts.load() >= 2);
    EXPECT_EQ(counts.exits.load(), counts.starts.load());
}

TEST(RpcThreads, FirstUsesAndClosesFromEightThreadsAtOnce)
{
    using AddOne = std::int32_t (*)(std::int32_t);
    rpc::ServerOptions options{};
    options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnFirst, 2U>{"OnFirst"},
                                               rpc::CallbackStubSet<OnSecond, 2U>{"OnSecond"}};
    const ThreadServer server{"thfirst", options};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    std::array<AddOne, 4U> added{};
    std::array<std::int32_t, 4U> fired{};
    {
        mpcabi::test::ThreadGroup group;
        mpcabi::test::StartBarrier firstUse{8U};
        mpcabi::test::StartBarrier closing{8U};
        for (std::size_t worker = 0U; worker < 8U; ++worker)
        {
            group.spawn(
                [&client, &group, &firstUse, &closing, &added, &fired, worker]
                {
                    firstUse.arriveAndWait();
                    if (worker < 4U)
                    {
                        // The first get() of one name, from 4 threads.
                        added[worker] = client.get<AddOne>("addOne");
                        group.check(added[worker](41) == 42, "a call through the trampoline of a first get()");
                    }
                    else if (worker < 6U)
                    {
                        // The first registrations of two types, from 2 threads each.
                        const OnFirst callback = client.registerCallback<OnFirst>(
                            "OnFirst", [](rpc::CallbackCall&, const FirstToken token) { return token.value + 1; });
                        fired[worker - 4U] =
                            client.get<std::int32_t (*)(OnFirst, std::int32_t)>("fireFirst")(callback, 10);
                    }
                    else
                    {
                        const OnSecond callback = client.registerCallback<OnSecond>(
                            "OnSecond", [](rpc::CallbackCall&, const SecondToken token) { return token.value + 1; });
                        fired[worker - 4U] =
                            client.get<std::int32_t (*)(OnSecond, std::int32_t)>("fireSecond")(callback, 20);
                    }
                    closing.arriveAndWait();
                    client.close();
                });
        }
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    for (const AddOne function : added)
    {
        EXPECT_TRUE(function == added[0]);
    }
    EXPECT_TRUE((fired == std::array<std::int32_t, 4U>{{11, 11, 21, 21}}));
    EXPECT_FALSE(client.isOpen());
    EXPECT_EQ(client.stats().registrations, 0U);
    EXPECT_EQ(client.stats().boundTrampolines, 0U);
    expectFailure(thrownBy([&added] { static_cast<void>(added[0](41)); }), ThrewTransportError, LastErrorCode::Closed,
                  {}, "a call through a trampoline after close()");
    EXPECT_TRUE(mpcabi::test::waitUntil([&server] { return server.server.stats().stubEntries == 0U; },
                                        std::chrono::seconds{5}));
    mpcabi::clearLastError();
}
