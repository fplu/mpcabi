// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The subjects of the 0.17.2 rpc unit tests on the rpc API: a full FunctionCollection, an endpoint in use, stack
// sizes, reaped and concurrent clients, paired local functions, distinct registrations of one handler, stubs that
// registrations reuse, nested calls from handlers, arguments larger than the stack, manual calls, the ABI marker and
// concurrent stop requests.

#include "support/transport_harness.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <mpcabi/rpc/detail/shared_layout.hpp>
#include <set>
#include <string>

namespace
{
    namespace rpc = mpcabi::rpc;
    namespace rd = mpcabi::rpc::detail;
    using mpcabi::LastErrorCode;
    using mpcabi::test::expectFailure;
    using mpcabi::test::ThrewRpcError;
    using mpcabi::test::ThrewTransportError;
    using mpcabi::test::thrownBy;
    using mpcabi::test::uniqueEndpoint;

    /// Parameters private to one callback type each.
    struct ValueToken final
    {
        std::int32_t value;
    };

    struct TextTag final
    {
        std::int32_t value;
    };

    struct ReuseToken final
    {
        std::int32_t value;
    };

    /// Larger than the 64-byte stacks of StackOverflowBeforeTransportIsReported.
    struct Large final
    {
        std::int32_t values[64];
    };

    using AddOne = std::int32_t (*)(std::int32_t);
    using OnValue = std::int32_t (*)(ValueToken);
    using OnText = std::int32_t (*)(const char*, TextTag);
    using OnReuse = std::int32_t (*)(ReuseToken);
    using FireValue = std::int32_t (*)(std::int32_t, OnValue);
    using FireReuse = std::int32_t (*)(std::int32_t, OnReuse);

    std::int32_t addOne(const std::int32_t value)
    {
        return value + 1;
    }

    std::int32_t fireValue(const std::int32_t value, const OnValue callback)
    {
        return callback(ValueToken{value + 1}) + 1;
    }

    std::int32_t fireReuse(const std::int32_t value, const OnReuse callback)
    {
        return callback(ReuseToken{value + 1}) + 1;
    }

    /// 1 for the string that emitText() passes. The client pairs it with its stub of OnText.
    std::int32_t isServerText(const char* const text, TextTag /*tag*/)
    {
        return (std::strcmp(text, "server-local text") == 0) ? 1 : 0;
    }

    std::int32_t emitText(const OnText callback)
    {
        return callback("server-local text", TextTag{0});
    }

    /// The handler of OnText: checks the copy of the server's string.
    std::int32_t checkServerText(rpc::CallbackCall& call, const char* const text, const TextTag tag)
    {
        return isServerText(call.copyCString(text), tag);
    }

    std::int32_t firstValue(const Large large)
    {
        return large.values[0];
    }

    std::int32_t countText(const rpc::RemoteStackAddress<char> text, const std::int32_t suffix)
    {
        return static_cast<std::int32_t>(std::strlen(rpc::currentStackPointer(text))) + suffix;
    }

    std::int32_t sumInts(const rpc::RemoteStackAddress<std::int32_t> values)
    {
        const std::int32_t* const data = rpc::currentStackPointer(values);
        std::int32_t total = 0;
        for (std::size_t index = 0U; index < values.count(); ++index)
        {
            total += data[index];
        }
        return total;
    }

    std::size_t fillInts(const rpc::RemoteStackAddress<std::int32_t> values)
    {
        std::int32_t* const data = rpc::currentStackPointer(values);
        for (std::size_t index = 0U; index < values.count(); ++index)
        {
            data[index] = static_cast<std::int32_t>(index * 11U);
        }
        return values.count();
    }

    /// Calls of meet() that arrived.
    std::atomic<int> gMeetings{0};

    std::atomic<std::uint64_t> gNextServerThread{1U};

    /// A number unique to the server thread that runs it, once two calls are in it at the same time; 0 when they do
    /// not meet within 5 s.
    std::uint64_t meet()
    {
        thread_local const std::uint64_t number = gNextServerThread.fetch_add(1U);
        gMeetings.fetch_add(1);
        return mpcabi::test::waitUntil([] { return gMeetings.load() >= 2; }, std::chrono::seconds{5}) ? number : 0U;
    }

    rpc::FunctionCollection functions()
    {
        rpc::FunctionCollection result;
        result.bind("addOne", &addOne);
        result.bind("fireValue", &fireValue);
        result.bind("fireReuse", &fireReuse);
        result.bind("emitText", &emitText);
        result.bind("firstValue", &firstValue);
        result.bind("countText", &countText);
        result.bind("sumInts", &sumInts);
        result.bind("fillInts", &fillInts);
        result.bind("meet", &meet);
        return result;
    }

    /// The stub sets of every Server of this file, so each callback type keeps one wire name and OnReuse its 2 stubs.
    rpc::ServerOptions options()
    {
        rpc::ServerOptions result{};
        result.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnValue, 8U>{"RpcOnValue"},
                                                  rpc::CallbackStubSet<OnText, 2U>{"RpcOnText", rpc::CopyCString<0U>{}},
                                                  rpc::CallbackStubSet<OnReuse, 2U>{"RpcOnReuse"}};
        return result;
    }

    /// A Server of functions() on a new endpoint whose name starts with `prefix`.
    struct ValueServer final
    {
        explicit ValueServer(const char* const prefix, const rpc::ServerOptions& serverOptions = options())
            : endpoint{uniqueEndpoint(prefix)}, server{endpoint.c_str(), functions(), serverOptions}
        {
        }

        std::string endpoint;
        rpc::Server server;
    };

    /// A handler that registers another callback and passes it to a nested call of fireValue(), `depth` levels deep;
    /// at depth 0 it adds 1.
    struct NestedHandler final
    {
        rpc::Client* client;
        FireValue fire;
        int depth;

        std::int32_t operator()(rpc::CallbackCall& /*call*/, const ValueToken token) const
        {
            if (depth == 0)
            {
                return token.value + 1;
            }
            const rpc::CallbackGuard<OnValue> nested =
                client->registerCallbackWithGuard<OnValue>("RpcOnValue", NestedHandler{client, fire, depth - 1});
            return fire(token.value + 1, nested.get()) + 1;
        }
    };

    template <std::size_t TIndex>
    std::int32_t addIndex(const std::int32_t value)
    {
        return value + static_cast<std::int32_t>(TIndex);
    }

    std::int32_t subtractOne(const std::int32_t value)
    {
        return value - 1;
    }

    std::string indexedName(const std::size_t index)
    {
        return "add_" + std::to_string(index);
    }
} // namespace

TEST(RpcFunctionCollection, BindsAndDispatchesMaxFunctionCountFunctions)
{
    // bind() scans its table, so above 4096 names the test binds 4096 and leaves the full table out.
    constexpr std::size_t count = (rpc::MaxFunctionCount <= 4096U) ? rpc::MaxFunctionCount : 4096U;
    // The first two, the middle and the last name reach functions of their own; the others share one.
    constexpr std::array<std::size_t, 4U> sampled{{0U, 1U, count / 2U, count - 1U}};
    const std::array<AddOne, 4U> sampledFunctions{
        {&addIndex<sampled[0]>, &addIndex<sampled[1]>, &addIndex<sampled[2]>, &addIndex<sampled[3]>}};
    rpc::FunctionCollection functions;
    for (std::size_t index = 0U; index < count; ++index)
    {
        AddOne function = &subtractOne;
        for (std::size_t sample = 0U; sample < sampled.size(); ++sample)
        {
            function = (sampled[sample] == index) ? sampledFunctions[sample] : function;
        }
        functions.bind(indexedName(index).c_str(), function);
    }
    if constexpr (count == rpc::MaxFunctionCount)
    {
        EXPECT_THROW(functions.bind("one_too_many", &subtractOne), rpc::RpcError);
    }
    const std::string endpoint = uniqueEndpoint("rpcfull");
    const rpc::Server server{endpoint.c_str(), functions};
    rpc::Client client = rpc::connect(endpoint.c_str());
    for (const std::size_t index : sampled)
    {
        if (index < count)
        {
            EXPECT_EQ(client.get<AddOne>(indexedName(index).c_str())(1000), 1000 + static_cast<std::int32_t>(index));
        }
    }
    mpcabi::clearLastError();
}

TEST(Rpc, ServerConstructorReportsListenerCreationFailure)
{
    const ValueServer first{"rpcinuse"};
    expectFailure(thrownBy([&first] { const rpc::Server second{first.endpoint.c_str(), functions()}; }), ThrewRpcError,
                  LastErrorCode::OsError, {"in use"}, "a second Server on a live endpoint");
    mpcabi::clearLastError();
}

TEST(Rpc, ClientUsesServerAdvertisedStackBytes)
{
    rpc::ServerOptions serverOptions = options();
    serverOptions.stackBytes = 512U;
    const ValueServer server{"rpcstack", serverOptions};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    EXPECT_EQ(client.stats().stackBytes, 512U);
    EXPECT_EQ(client.get<AddOne>("addOne")(41), 42);
}

TEST(Rpc, ServerDefaultsUseExpectedSessionSizing)
{
    const ValueServer server{"rpcdefaults"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    EXPECT_EQ(client.stats().stackBytes, rpc::DefaultStackBytes);
    EXPECT_EQ(client.get<AddOne>("addOne")(41), 42);
}

TEST(Rpc, ReapsCleanlyDisconnectedDynamicSessionThreads)
{
    const ValueServer server{"rpcreap"};
    for (std::int32_t index = 0; index < 16; ++index)
    {
        rpc::Client client = rpc::connect(server.endpoint.c_str());
        EXPECT_EQ(client.get<AddOne>("addOne")(index), index + 1);
    }
    mpcabi::test::expectWithin([&server] { return server.server.stats().connections == 0U; }, std::chrono::seconds{5},
                               "the server reaping the closed connections");
}

TEST(Rpc, AllowsConcurrentCallsFromOneClient)
{
    const ValueServer server{"rpcconcurrent"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const AddOne remoteAddOne = client.get<AddOne>("addOne");
    mpcabi::test::ThreadGroup group;
    for (std::int32_t worker = 0; worker < 4; ++worker)
    {
        group.spawn(
            [remoteAddOne, worker, &group]
            {
                for (std::int32_t call = 0; call < 16; ++call)
                {
                    const std::int32_t input = (worker * 1000) + call;
                    group.check(remoteAddOne(input) == (input + 1), "a concurrent call returned a wrong value");
                }
            });
    }
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);
}

TEST(Rpc, ConvertsRegisteredLocalFunctionPointerPairOnTypedCall)
{
    const ValueServer server{"rpcpairtyped"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto emit = client.get<std::int32_t (*)(OnText)>("emitText");
    const rpc::CallbackGuard<OnText> callback =
        client.registerCallbackWithGuard<OnText>("RpcOnText", &isServerText, &checkServerText);
    EXPECT_TRUE(callback.get() != nullptr);
    // The call passes the local function, which stands for the stub.
    EXPECT_EQ(emit(&isServerText), 1);
}

TEST(Rpc, ConvertsRegisteredLocalFunctionPointerPairOnManualCall)
{
    const ValueServer server{"rpcpairmanual"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto emit =
        client.getManual<std::int32_t (*)(OnText)>("emitText",
                                                   [](rpc::ManualCall<std::int32_t>& call, const OnText callback)
                                                   {
                                                       OnText remote = nullptr;
                                                       EXPECT_TRUE(call.tryResolveCallback(callback, remote));
                                                       EXPECT_TRUE(remote != nullptr);
                                                       return call.invoke(call.resolveCallback(callback));
                                                   });
    const rpc::CallbackGuard<OnText> callback =
        client.registerCallbackWithGuard<OnText>("RpcOnText", &isServerText, &checkServerText);
    EXPECT_TRUE(callback.get() != nullptr);
    EXPECT_EQ(emit(&isServerText), 1);
}

TEST(Rpc, RejectsUnregisteredFunctionPointerCallbackArgument)
{
    const ValueServer server{"rpcunregistered"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto emit = client.get<std::int32_t (*)(OnText)>("emitText");
    EXPECT_THROW(static_cast<void>(emit(&isServerText)), rpc::CallbackError);
    mpcabi::clearLastError();
}

TEST(Rpc, SameLvalueCallableGetsRegistrationsOfItsOwnGuarded)
{
    const ValueServer server{"rpcownguarded"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const FireValue fire = client.get<FireValue>("fireValue");
    int callCount = 0;
    const auto handler = [&callCount](rpc::CallbackCall& /*call*/, const ValueToken token)
    {
        ++callCount;
        return token.value + 1;
    };

    rpc::CallbackGuard<OnValue> first = client.registerCallbackWithGuard<OnValue>("RpcOnValue", handler);
    rpc::CallbackGuard<OnValue> second = client.registerCallbackWithGuard<OnValue>("RpcOnValue", handler);
    EXPECT_TRUE(first.get() != second.get());
    EXPECT_EQ(fire(10, first.get()), 13);
    EXPECT_EQ(fire(20, second.get()), 23);
    EXPECT_EQ(callCount, 2);

    first.reset();
    EXPECT_EQ(fire(30, second.get()), 33);
    EXPECT_EQ(callCount, 3);

    second.reset();
    const rpc::CallbackGuard<OnValue> third = client.registerCallbackWithGuard<OnValue>("RpcOnValue", handler);
    EXPECT_EQ(fire(40, third.get()), 43);
    EXPECT_EQ(callCount, 4);
}

TEST(Rpc, SameLvalueCallableGetsRegistrationsOfItsOwnUnguarded)
{
    const ValueServer server{"rpcownunguarded"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const FireValue fire = client.get<FireValue>("fireValue");
    int callCount = 0;
    const auto handler = [&callCount](rpc::CallbackCall& /*call*/, const ValueToken token)
    {
        ++callCount;
        return token.value + 1;
    };

    const OnValue first = client.registerCallback<OnValue>("RpcOnValue", handler);
    const OnValue second = client.registerCallback<OnValue>("RpcOnValue", handler);
    EXPECT_TRUE(first != second);
    client.unregisterCallback(first);
    EXPECT_EQ(fire(50, second), 53);
    EXPECT_EQ(callCount, 1);

    client.unregisterCallback(second);
    const OnValue third = client.registerCallback<OnValue>("RpcOnValue", handler);
    EXPECT_EQ(fire(60, third), 63);
    EXPECT_EQ(callCount, 2);
    client.unregisterCallback(third);
}

TEST(Rpc, RegistrationsReuseFreedStubs)
{
    const ValueServer server{"rpcreuse"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const FireReuse fire = client.get<FireReuse>("fireReuse");
    std::set<OnReuse> stubs;
    int callCount = 0;
    for (std::int32_t index = 0; index < 16; ++index)
    {
        {
            const rpc::CallbackGuard<OnReuse> callback = client.registerCallbackWithGuard<OnReuse>(
                "RpcOnReuse",
                [&callCount, index](rpc::CallbackCall& /*call*/, const ReuseToken token)
                {
                    ++callCount;
                    return token.value + index;
                });
            stubs.insert(callback.get());
            EXPECT_EQ(fire(1, callback.get()), index + 3);
        }
        // The server frees the stub once the release reached it.
        mpcabi::test::expectWithin([&server] { return server.server.stats().stubEntries == 0U; },
                                   std::chrono::seconds{5}, "the server freeing the stub");
    }
    EXPECT_EQ(callCount, 16);
    // The 2 stubs of OnReuse served all 16 registrations.
    EXPECT_TRUE(stubs.size() <= 2U);
}

TEST(Rpc, DispatchesNestedReentrantCallbackAndCall)
{
    const ValueServer server{"rpcnested"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const FireValue fire = client.get<FireValue>("fireValue");
    const rpc::CallbackGuard<OnValue> callback =
        client.registerCallbackWithGuard<OnValue>("RpcOnValue", NestedHandler{&client, fire, 1});
    EXPECT_EQ(fire(1, callback.get()), 8);
}

TEST(Rpc, RepeatsNestedRpcWithoutDeadlock)
{
    const ValueServer server{"rpcnestedrepeat"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const FireValue fire = client.get<FireValue>("fireValue");
    const rpc::CallbackGuard<OnValue> callback =
        client.registerCallbackWithGuard<OnValue>("RpcOnValue", NestedHandler{&client, fire, 1});
    for (std::int32_t index = 0; index < 16; ++index)
    {
        EXPECT_EQ(fire(index, callback.get()), index + 7);
        // The handler's own registration ended; the server frees its stub before the next round needs one.
        mpcabi::test::expectWithin([&server] { return server.server.stats().stubEntries == 1U; },
                                   std::chrono::seconds{5}, "the server freeing the nested stub");
    }
}

TEST(Rpc, DispatchesMultiLevelNestedRpcWithoutDeadlock)
{
    const ValueServer server{"rpcmultilevel"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const FireValue fire = client.get<FireValue>("fireValue");
    const rpc::CallbackGuard<OnValue> callback =
        client.registerCallbackWithGuard<OnValue>("RpcOnValue", NestedHandler{&client, fire, 3});
    EXPECT_EQ(fire(5, callback.get()), 20);
}

TEST(Rpc, StackOverflowBeforeTransportIsReported)
{
    rpc::ServerOptions serverOptions = options();
    serverOptions.stackBytes = 64U;
    const ValueServer server{"rpcoverflow", serverOptions};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto remoteFirst = client.get<std::int32_t (*)(Large)>("firstValue");
    EXPECT_THROW(static_cast<void>(remoteFirst(Large{})), rpc::StackError);
    EXPECT_EQ(static_cast<int>(mpcabi::lastErrorCode()), static_cast<int>(LastErrorCode::Exhausted));
    mpcabi::clearLastError();
}

TEST(Rpc, ManualCallPushesStackValuesAndPassesRemoteAddresses)
{
    const ValueServer server{"rpcmanual"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto count = client.getManual<std::int32_t (*)(const char*, std::int32_t)>(
        "countText", [](rpc::ManualCall<std::int32_t>& call, const char* const text, const std::int32_t suffix)
        { return call.invoke(call.pushArray(text, std::strlen(text) + 1U), suffix); });
    EXPECT_EQ(count("stack text", 3), 13);

    const auto sum = client.getManual<std::int32_t (*)(const std::int32_t*, std::size_t)>(
        "sumInts", [](rpc::ManualCall<std::int32_t>& call, const std::int32_t* const values, const std::size_t size)
        { return call.invoke(call.pushArray(values, size)); });
    const std::array<std::int32_t, 4U> values{{1, 2, 3, 4}};
    EXPECT_EQ(sum(values.data(), values.size()), 10);

    // The server function fills what the call reserved, and a copy-back brings it to the caller.
    const auto fill = client.getManual<std::size_t (*)(std::int32_t*, std::size_t)>(
        "fillInts",
        [](rpc::ManualCall<std::size_t>& call, std::int32_t* const output, const std::size_t size)
        {
            const rpc::RemoteStackAddress<std::int32_t> address = call.pushUninitialized<std::int32_t>(size);
            call.writer().copyBackOnReturn(output, address);
            return call.invoke(address);
        });
    std::array<std::int32_t, 3U> output{{101, 102, 103}};
    EXPECT_EQ(fill(output.data(), output.size()), 3U);
    EXPECT_TRUE((output == std::array<std::int32_t, 3U>{{0, 11, 22}}));
}

TEST(Rpc, AbiMarkerFollowsTheDataModel)
{
    // The marker hashes the data model and the layout revision. A peer with another data model (a 32-bit build of the
    // same tree, for example) reads the pointers and sizes in call payloads differently, so each value must change it.
    const rd::DataModel native = rd::NativeDataModel;
    EXPECT_EQ(rd::abiMarkerFor(native), rd::TransportAbiMarker);
    for (std::size_t field = 0U; field < 4U; ++field)
    {
        rd::DataModel other = native;
        std::uint64_t* const values[4] = {&other.pointerBytes, &other.sizeBytes, &other.uint64Alignment,
                                          &other.maxAlignment};
        *values[field] = (*values[field] == 4U) ? 8U : 4U;
        EXPECT_FALSE(rd::abiMarkerFor(other) == rd::TransportAbiMarker);
    }
}

TEST(Rpc, StopCanBeRequestedConcurrently)
{
    ValueServer server{"rpcstop"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const AddOne remoteAddOne = client.get<AddOne>("addOne");
    EXPECT_EQ(remoteAddOne(1), 2);
    {
        mpcabi::test::ThreadGroup group;
        mpcabi::test::StartBarrier barrier{4U};
        for (int requester = 0; requester < 4; ++requester)
        {
            group.spawn(
                [&server, &barrier]
                {
                    barrier.arriveAndWait();
                    for (int request = 0; request < 4; ++request)
                    {
                        server.server.requestStop();
                    }
                });
        }
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    server.server.run();
    expectFailure(thrownBy([remoteAddOne] { static_cast<void>(remoteAddOne(2)); }), ThrewTransportError,
                  LastErrorCode::Closed, {}, "a call after the stop");
    mpcabi::clearLastError();
}

TEST(TransportApi, CallsOfOneClientRunOnDistinctServerThreads)
{
    // Each client thread has a link and a server thread of its own, so the two calls are in the server at once.
    gMeetings.store(0);
    const ValueServer server{"rpcmeet"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto remoteMeet = client.get<std::uint64_t (*)()>("meet");
    std::array<std::uint64_t, 2U> serverThreads{};
    {
        mpcabi::test::ThreadGroup group;
        for (std::uint64_t& serverThread : serverThreads)
        {
            group.spawn([remoteMeet, &serverThread] { serverThread = remoteMeet(); });
        }
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE((serverThreads[0] != 0U) && (serverThreads[1] != 0U));
    EXPECT_TRUE(serverThreads[0] != serverThreads[1]);
}
