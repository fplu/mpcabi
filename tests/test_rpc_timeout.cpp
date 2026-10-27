// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The timeout of Client::get(): a call past it closes the Client while the server function runs on, the range and the
// binding rules of the value, the failure value of a noexcept pointer, and the races of the timeout with a close and
// with a callback handler on the waiting thread.

#include "support/transport_harness.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <initializer_list>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <string>

namespace
{
    namespace rpc = mpcabi::rpc;
    using mpcabi::LastErrorCode;
    using mpcabi::test::expectFailure;
    using mpcabi::test::ThrewRpcError;
    using mpcabi::test::ThrewTransportError;
    using mpcabi::test::Thrown;
    using mpcabi::test::thrownBy;
    using std::chrono::milliseconds;

    /// The status of holdStatus(), a type of this file, so that no CallbackPolicy of another file reaches its
    /// signature.
    enum class TimedStatus : std::int32_t
    {
        Ok = 0,
        Failed = 1,
        FromStandIn = 2
    };

    /// The parameter of the callback type of tickTwice(), private to it.
    struct Tick final
    {
        std::int32_t value;
    };

    using OnTick = void (*)(Tick);
    using Echo = std::int32_t (*)(std::int32_t);
    using HoldStatus = TimedStatus (*)(TimedStatus) noexcept;

    /// Where the server functions below wait until the test opens it.
    mpcabi::test::Gate* gGate = nullptr;

    /// Calls of hold() that returned.
    std::atomic<int> gReturned{0};
} // namespace

namespace mpcabi::rpc
{
    template <>
    struct FailureValue<TimedStatus>
    {
        static TimedStatus onFailure(LastErrorCode /*code*/) noexcept
        {
            return TimedStatus::Failed;
        }
    };
} // namespace mpcabi::rpc

namespace
{
    std::int32_t echo(const std::int32_t value)
    {
        return value;
    }

    std::int32_t hold(const std::int32_t value)
    {
        static_cast<void>(gGate->pass());
        ++gReturned;
        return value;
    }

    TimedStatus holdStatus(const TimedStatus status)
    {
        static_cast<void>(gGate->pass());
        return status;
    }

    std::int32_t tickTwice(const OnTick tick)
    {
        tick(Tick{1});
        tick(Tick{2});
        return 2;
    }

    /// A Server of the functions above on a new endpoint whose name starts with `prefix`.
    struct TimeoutServer final
    {
        explicit TimeoutServer(const char* const prefix)
            : endpoint{mpcabi::test::uniqueEndpoint(prefix)}, server{endpoint.c_str(), functions(), options()}
        {
        }

        static rpc::FunctionCollection functions()
        {
            rpc::FunctionCollection result;
            result.bind("echo", &echo);
            result.bind("hold", &hold);
            result.bind("holdStatus", &holdStatus);
            result.bind("tickTwice", &tickTwice);
            return result;
        }

        static rpc::ServerOptions options()
        {
            rpc::ServerOptions result{};
            result.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnTick, 1U>{"OnTick"}};
            return result;
        }

        std::string endpoint;
        rpc::Server server;
    };

    /// The two closes of TimedOutCallAndACloseFromAnotherThreadBothReturn.
    struct CloseRace final
    {
        std::atomic<bool> firstCloseJoins{false};
        std::atomic<bool> secondCloseCalled{false};
    };

    /// Exit hook of the client's watcher, which the close of the timed-out call joins: holds that close until another
    /// thread calls close() too.
    void holdTheFirstClose(void* const user) noexcept
    {
        CloseRace& race = *static_cast<CloseRace*>(user);
        race.firstCloseJoins.store(true);
        static_cast<void>(
            mpcabi::test::waitUntil([&race] { return race.secondCloseCalled.load(); }, milliseconds{10000}));
    }
} // namespace

TEST(RpcTimeout, CallPastItsTimeoutClosesTheClientAndTheServerRunsOn)
{
    mpcabi::test::Gate gate;
    gGate = &gate;
    gReturned = 0;
    const TimeoutServer server{"rtpast"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    rpc::Client other = rpc::connect(server.endpoint.c_str());
    const Echo held = client.get<Echo>("hold", milliseconds{500});
    const Echo quick = client.get<Echo>("echo");
    const Echo otherHeld = other.get<Echo>("hold");
    // The link and its server thread exist before the timed call, so its server function starts at once.
    EXPECT_EQ(quick(1), 1);
    {
        mpcabi::test::ThreadGroup group;
        const mpcabi::test::OpenOnExit openGate{gate};
        std::atomic<std::int32_t> otherResult{0};
        group.spawn([&otherResult, otherHeld] { otherResult = otherHeld(7); });
        EXPECT_TRUE(gate.waitForArrivals(1, milliseconds{10000}));
        const auto start = std::chrono::steady_clock::now();
        const Thrown thrown = thrownBy([held] { static_cast<void>(held(2)); });
        const auto elapsed = std::chrono::steady_clock::now() - start;
        expectFailure(thrown, ThrewTransportError, LastErrorCode::Timeout,
                      {"the call of hold got no reply within its timeout of 500 ms"}, "a call past its timeout");
        EXPECT_TRUE(elapsed >= milliseconds{500});
        EXPECT_TRUE(elapsed < milliseconds{10000});
        EXPECT_FALSE(client.isOpen());
        expectFailure(thrownBy([quick] { static_cast<void>(quick(3)); }), ThrewTransportError, LastErrorCode::Closed,
                      {}, "another pointer of the closed Client");
        // Both server functions run, the server serves its other clients, and a call without a timeout waits on.
        EXPECT_TRUE(gate.waitForArrivals(2, milliseconds{10000}));
        EXPECT_EQ(other.get<Echo>("echo")(4), 4);
        EXPECT_EQ(gReturned.load(), 0);
        gate.open();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
        EXPECT_EQ(otherResult.load(), 7);
    }
    EXPECT_TRUE(mpcabi::test::waitUntil([] { return gReturned.load() == 2; }, milliseconds{10000}));
    mpcabi::clearLastError();
}

TEST(RpcTimeout, CallWithinItsTimeoutReturnsItsResult)
{
    const TimeoutServer server{"rtwithin"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const Echo timed = client.get<Echo>("echo", milliseconds{10000});
    EXPECT_EQ(timed(5), 5);
    EXPECT_TRUE(client.get<Echo>("echo", milliseconds{10000}) == timed);
    EXPECT_TRUE(client.isOpen());
}

TEST(RpcTimeout, TimeoutIsCheckedAndKeptPerName)
{
    const TimeoutServer server{"rtrange"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    for (const milliseconds timeout : {milliseconds{0}, milliseconds{-1}, milliseconds{3600001}})
    {
        expectFailure(thrownBy([&client, timeout] { static_cast<void>(client.get<Echo>("echo", timeout)); }),
                      ThrewRpcError, LastErrorCode::InvalidArgument,
                      {"the timeout of function \"echo\" is " + std::to_string(timeout.count()) +
                       " ms; it must be between 1 ms and 1 h"},
                      "a timeout out of range");
    }
    const Echo longest = client.get<Echo>("echo", std::chrono::hours{1});
    EXPECT_TRUE(client.get<Echo>("echo", std::chrono::hours{1}) == longest);
    expectFailure(thrownBy([&client] { static_cast<void>(client.get<Echo>("echo", milliseconds{1})); }), ThrewRpcError,
                  LastErrorCode::InvalidArgument, {"\"echo\"", "another timeout"}, "another timeout");
    expectFailure(thrownBy([&client] { static_cast<void>(client.get<Echo>("echo")); }), ThrewRpcError,
                  LastErrorCode::InvalidArgument, {"\"echo\"", "timeout"}, "no timeout after one");
    static_cast<void>(client.get<Echo>("hold"));
    expectFailure(thrownBy([&client] { static_cast<void>(client.get<Echo>("hold", milliseconds{1})); }), ThrewRpcError,
                  LastErrorCode::InvalidArgument, {"\"hold\"", "timeout"}, "a timeout after none");
    const HoldStatus standIn = [](TimedStatus) noexcept { return TimedStatus::FromStandIn; };
    static_cast<void>(client.get<HoldStatus>("holdStatus", milliseconds{1}, standIn));
    expectFailure(thrownBy([&client, standIn] { static_cast<void>(client.get<HoldStatus>("holdStatus", standIn)); }),
                  ThrewRpcError, LastErrorCode::InvalidArgument, {"\"holdStatus\"", "timeout"},
                  "the stand-in without its timeout");
    // Another Client binds the name on its own.
    rpc::Client other = rpc::connect(server.endpoint.c_str());
    EXPECT_TRUE(other.get<Echo>("echo", milliseconds{1}) != longest);
    mpcabi::clearLastError();
}

TEST(RpcTimeout, NoexceptPointerReportsTheTimeoutThroughItsStandInOrFailureValue)
{
    mpcabi::test::Gate gate;
    gGate = &gate;
    const TimeoutServer server{"rtnoexcept"};
    const mpcabi::test::OpenOnExit openGate{gate};
    rpc::Client first = rpc::connect(server.endpoint.c_str());
    rpc::Client second = rpc::connect(server.endpoint.c_str());
    const HoldStatus withStandIn = first.get<HoldStatus>("holdStatus", milliseconds{200},
                                                         [](TimedStatus) noexcept { return TimedStatus::FromStandIn; });
    const HoldStatus withFailureValue = second.get<HoldStatus>("holdStatus", milliseconds{200});
    EXPECT_TRUE(withStandIn(TimedStatus::Ok) == TimedStatus::FromStandIn);
    EXPECT_TRUE(mpcabi::lastErrorCode() == LastErrorCode::Timeout);
    EXPECT_FALSE(first.isOpen());
    EXPECT_TRUE(withFailureValue(TimedStatus::Ok) == TimedStatus::Failed);
    EXPECT_TRUE(mpcabi::lastErrorCode() == LastErrorCode::Timeout);
    EXPECT_FALSE(second.isOpen());
    mpcabi::clearLastError();
}

TEST(RpcTimeout, CloseFromAnotherThreadEndsATimedCallFirst)
{
    mpcabi::test::Gate gate;
    gGate = &gate;
    const TimeoutServer server{"rtclosefirst"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const Echo held = client.get<Echo>("hold", milliseconds{10000});
    Thrown thrown{};
    {
        mpcabi::test::ThreadGroup group;
        const mpcabi::test::OpenOnExit openGate{gate};
        group.spawn(
            [&client, &gate]
            {
                static_cast<void>(gate.waitForArrivals(1, milliseconds{10000}));
                client.close();
            });
        thrown = thrownBy([held] { static_cast<void>(held(1)); });
    }
    expectFailure(thrown, ThrewTransportError, LastErrorCode::Closed,
                  {"the connection closed during the call of hold; its outcome is unknown"},
                  "a close before the timeout");
    mpcabi::clearLastError();
}

TEST(RpcTimeout, TimedOutCallAndACloseFromAnotherThreadBothReturn)
{
    mpcabi::test::Gate gate;
    gGate = &gate;
    CloseRace race{};
    const TimeoutServer server{"rtcloserace"};
    const mpcabi::test::OpenOnExit openGate{gate};
    rpc::ConnectOptions options{};
    options.threadOptions.onExit = &holdTheFirstClose;
    options.threadOptions.user = &race;
    rpc::Client client = rpc::connect(server.endpoint.c_str(), options);
    const Echo held = client.get<Echo>("hold", milliseconds{200});
    Thrown thrown{};
    {
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [&client, &race]
            {
                static_cast<void>(
                    mpcabi::test::waitUntil([&race] { return race.firstCloseJoins.load(); }, milliseconds{10000}));
                race.secondCloseCalled.store(true);
                client.close();
            });
        thrown = thrownBy([held] { static_cast<void>(held(1)); });
    }
    expectFailure(thrown, ThrewTransportError, LastErrorCode::Timeout, {"call of hold"}, "a close during the timeout");
    EXPECT_TRUE(race.secondCloseCalled.load());
    EXPECT_FALSE(client.isOpen());
    mpcabi::clearLastError();
}

TEST(RpcTimeout, HandlerOnTheWaitingThreadFinishesAndNoCallbackStartsAfterTheTimeout)
{
    const TimeoutServer server{"rtnested"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const milliseconds timeout{500};
    std::atomic<int> ticks{0};
    std::atomic<bool> returned{false};
    const OnTick tick = client.registerCallback<OnTick>(
        "OnTick",
        [&ticks, &returned, timeout](rpc::CallbackCall&, Tick)
        {
            ++ticks;
            // The call's timeout started before the server called back, so it passes during this handler.
            const auto start = std::chrono::steady_clock::now();
            static_cast<void>(mpcabi::test::waitUntil([start, timeout]
                                                      { return (std::chrono::steady_clock::now() - start) > timeout; },
                                                      milliseconds{10000}));
            returned.store(true);
        });
    const auto tickTwice = client.get<std::int32_t (*)(OnTick)>("tickTwice", timeout);
    const Thrown thrown = thrownBy([tickTwice, tick] { static_cast<void>(tickTwice(tick)); });
    EXPECT_TRUE(returned.load());
    expectFailure(thrown, ThrewTransportError, LastErrorCode::Timeout, {"call of tickTwice"},
                  "a handler past the timeout");
    EXPECT_EQ(ticks.load(), 1);
    EXPECT_FALSE(client.isOpen());
    mpcabi::clearLastError();
}
