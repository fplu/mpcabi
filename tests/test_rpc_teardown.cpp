// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Teardown of the rpc API: the last Client handle destroyed during a call, a stop, run() and the
// Server's destructor inside a server function, a thread_local Client, close() inside callback handlers, an unregister
// racing the calls of its handler, and a close while server threads call the client back.

#include "support/transport_harness.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <memory>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <mutex>
#include <string>

namespace
{
    namespace rpc = mpcabi::rpc;
    using mpcabi::LastErrorCode;
    using mpcabi::test::expectFailure;
    using mpcabi::test::ThrewTransportError;
    using mpcabi::test::thrownBy;

    using Number = std::uint32_t (*)();

    /// Parameters private to one callback type each.
    struct CloseToken final
    {
        std::int32_t value;
    };

    struct CountToken final
    {
        std::int32_t value;
    };

    struct FireToken final
    {
        std::int32_t value;
    };

    using OnClose = std::int32_t (*)(CloseToken);
    using OnCount = std::int32_t (*)(CountToken);
    using OnFire = std::int32_t (*)(FireToken);

    /// The callbacks that server functions keep for threads of the server to call.
    std::atomic<OnClose> gKeptClose{nullptr};
    std::atomic<OnCount> gKeptCount{nullptr};
    std::atomic<OnFire> gKeptFire{nullptr};

    /// The result of a call of a callback and the last error it left.
    struct Outcome final
    {
        std::int32_t result;
        std::int32_t code;
    };

    /// Where wait() waits.
    mpcabi::test::Gate gWaitGate;

    /// The server that stopAndRun() stops, and the one destroyServer() destroys. The mutex orders the reset before
    /// the test's check, which the call orders only through two mappings of the link, which ThreadSanitizer cannot
    /// relate.
    rpc::Server* gServer = nullptr;
    std::mutex gOwnedServerMutex;
    std::unique_ptr<rpc::Server> gOwnedServer;

    void wait()
    {
        static_cast<void>(gWaitGate.pass());
    }

    /// 1 when run() refused to wait on the server's own thread with RuntimeError.
    std::uint32_t stopAndRun()
    {
        gServer->requestStop();
        try
        {
            gServer->run();
        }
        catch (const rpc::RpcError& error)
        {
            return (error.code() == LastErrorCode::RuntimeError) ? 1U : 2U;
        }
        return 0U;
    }

    std::uint32_t destroyServer()
    {
        const std::lock_guard<std::mutex> lock{gOwnedServerMutex};
        gOwnedServer.reset();
        return 7U;
    }

    std::uint32_t answer()
    {
        return 42U;
    }

    std::int32_t fireClose(const OnClose callback)
    {
        return callback(CloseToken{0});
    }

    void keepClose(const OnClose callback)
    {
        gKeptClose.store(callback);
    }

    void keepCount(const OnCount callback)
    {
        gKeptCount.store(callback);
    }

    void keepFire(const OnFire callback)
    {
        gKeptFire.store(callback);
    }

    rpc::FunctionCollection functions()
    {
        rpc::FunctionCollection result;
        result.bind("wait", &wait);
        result.bind("stopAndRun", &stopAndRun);
        result.bind("destroyServer", &destroyServer);
        result.bind("answer", &answer);
        result.bind("fireClose", &fireClose);
        result.bind("keepClose", &keepClose);
        result.bind("keepCount", &keepCount);
        result.bind("keepFire", &keepFire);
        return result;
    }

    rpc::ServerOptions callbackOptions()
    {
        rpc::ServerOptions result{};
        result.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnClose, 1U>{"OnClose"},
                                                  rpc::CallbackStubSet<OnCount, 1U>{"OnCount"},
                                                  rpc::CallbackStubSet<OnFire, 1U>{"OnFire"}};
        return result;
    }

    bool waitUntilClosed(const rpc::Client& client)
    {
        return mpcabi::test::waitUntil([&client] { return !client.isOpen(); }, std::chrono::seconds{5});
    }
} // namespace

TEST(RpcTeardown, DestroyingTheLastHandleEndsACallInProgress)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tdhandle");
    const rpc::Server server{endpoint.c_str(), functions()};
    auto client = std::make_unique<rpc::Client>(rpc::connect(endpoint.c_str()));
    const auto remoteWait = client->get<void (*)()>("wait");
    mpcabi::test::Thrown ended{};
    {
        mpcabi::test::ThreadGroup group;
        const mpcabi::test::OpenOnExit openOnExit{gWaitGate};
        group.spawn([remoteWait, &ended] { ended = thrownBy([remoteWait] { remoteWait(); }); });
        EXPECT_TRUE(gWaitGate.waitForArrivals(1, std::chrono::seconds{5}));
        client.reset();
        // The call ends while wait() still runs on the server.
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    expectFailure(ended, ThrewTransportError, LastErrorCode::Closed, {}, "a call whose Client was destroyed");
    mpcabi::clearLastError();
}

TEST(RpcTeardown, StopAndRunInsideAServerFunction)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tdstop");
    rpc::Server server{endpoint.c_str(), functions()};
    gServer = &server;
    rpc::Client client = rpc::connect(endpoint.c_str());
    // The call gets its reply although its function stopped the server.
    EXPECT_EQ(client.get<Number>("stopAndRun")(), 1U);
    server.run();
    gServer = nullptr;
    EXPECT_TRUE(waitUntilClosed(client));
}

TEST(RpcTeardown, DestroyingTheServerInsideAServerFunctionReturns)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tddestroy");
    gOwnedServer = std::make_unique<rpc::Server>(endpoint.c_str(), functions());
    rpc::Client client = rpc::connect(endpoint.c_str());
    EXPECT_EQ(client.get<Number>("destroyServer")(), 7U);
    {
        const std::lock_guard<std::mutex> lock{gOwnedServerMutex};
        EXPECT_TRUE(gOwnedServer == nullptr);
    }
    // The server stopped, and its threads end on their own: the endpoint is free again.
    EXPECT_TRUE(waitUntilClosed(client));
    const auto restarted = [&endpoint]
    {
        return thrownBy([&endpoint] { const rpc::Server again{endpoint.c_str(), functions()}; }).kind ==
               mpcabi::test::ThrewNothing;
    };
    EXPECT_TRUE(mpcabi::test::waitUntil(restarted, std::chrono::seconds{5}));
    mpcabi::clearLastError();
}

TEST(RpcTeardown, ThreadLocalClientClosesAtThreadExit)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tdlocal");
    const rpc::Server server{endpoint.c_str(), functions()};
    std::uint32_t result = 0U;
    {
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [&endpoint, &result]
            {
                thread_local rpc::Client client = rpc::connect(endpoint.c_str());
                result = client.get<Number>("answer")();
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(result, 42U);
    // Its destructor closed the connection when the thread ended.
    EXPECT_TRUE(
        mpcabi::test::waitUntil([&server] { return server.stats().connections == 0U; }, std::chrono::seconds{5}));
}

TEST(RpcTeardown, CloseInsideASynchronousHandlerEndsTheOuterCall)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tdclosesync");
    const rpc::Server server{endpoint.c_str(), functions(), callbackOptions()};
    rpc::Client client = rpc::connect(endpoint.c_str());
    bool openAfterClose = true;
    const OnClose callback = client.registerCallback<OnClose>("OnClose",
                                                              [&client, &openAfterClose](rpc::CallbackCall&, CloseToken)
                                                              {
                                                                  client.close();
                                                                  openAfterClose = client.isOpen();
                                                                  return 1;
                                                              });
    const auto remoteFire = client.get<std::int32_t (*)(OnClose)>("fireClose");
    // The handler runs nested in this thread's call and returns; the call then ends with the connection.
    expectFailure(thrownBy([remoteFire, callback] { static_cast<void>(remoteFire(callback)); }), ThrewTransportError,
                  LastErrorCode::Closed, {}, "the call whose handler closed its Client");
    EXPECT_FALSE(openAfterClose);
    EXPECT_FALSE(client.isOpen());
    mpcabi::clearLastError();
}

TEST(RpcTeardown, CloseInsideAnAsynchronousHandlerDoesNotJoinItsThread)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tdcloseasync");
    const rpc::Server server{endpoint.c_str(), functions(), callbackOptions()};
    rpc::Client client = rpc::connect(endpoint.c_str());
    // 1 while the handler runs, then 2 when close() left the Client open, 3 when it left it closed.
    std::atomic<int> handlerState{0};
    const OnClose callback = client.registerCallback<OnClose>("OnClose",
                                                              [&client, &handlerState](rpc::CallbackCall&, CloseToken)
                                                              {
                                                                  handlerState.store(1);
                                                                  client.close();
                                                                  handlerState.store(client.isOpen() ? 2 : 3);
                                                                  return 1;
                                                              });
    client.get<void (*)(OnClose)>("keepClose")(callback);
    {
        // A thread of the server calls the client back, so the handler runs on a callback thread of the Client.
        mpcabi::test::ThreadGroup group;
        group.spawn([] { static_cast<void>(gKeptClose.load()(CloseToken{0})); });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    // The firing may return before the handler does: the close ends the callback link first.
    mpcabi::test::expectWithin([&handlerState] { return handlerState.load() > 1; }, std::chrono::seconds{5},
                               "the handler returning from close()");
    EXPECT_EQ(handlerState.load(), 3);
    EXPECT_FALSE(client.isOpen());
    mpcabi::clearLastError();
}

TEST(RpcTeardown, NoHandlerCallStartsOnceUnregisterReturned)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tdunregister");
    const rpc::Server server{endpoint.c_str(), functions(), callbackOptions()};
    rpc::Client client = rpc::connect(endpoint.c_str());
    mpcabi::test::Gate fifthCall;
    auto counter = std::make_unique<std::atomic<std::int32_t>>(0);
    const OnCount callback =
        client.registerCallback<OnCount>("OnCount",
                                         [count = counter.get(), &fifthCall](rpc::CallbackCall&, CountToken)
                                         {
                                             const std::int32_t calls = count->fetch_add(1) + 1;
                                             if (calls == 5)
                                             {
                                                 static_cast<void>(fifthCall.pass());
                                             }
                                             return calls;
                                         });
    client.get<void (*)(OnCount)>("keepCount")(callback);
    std::array<std::int32_t, 20U> results{};
    std::atomic<bool> unregistered{false};
    bool waited = false;
    std::int32_t callsAtReturn = 0;
    {
        mpcabi::test::ThreadGroup group;
        const mpcabi::test::OpenOnExit openOnExit{fifthCall};
        // A thread of the server calls the callback 20 times; the fifth call waits at the gate.
        group.spawn(
            [&results]
            {
                for (std::int32_t& result : results)
                {
                    result = gKeptCount.load()(CountToken{0});
                }
            });
        EXPECT_TRUE(fifthCall.waitForArrivals(1, std::chrono::seconds{5}));
        group.spawn(
            [&client, callback, &counter, &unregistered, &callsAtReturn]
            {
                client.unregisterCallback(callback);
                unregistered.store(true);
                callsAtReturn = counter->load();
                // What the handler uses is gone: a call that started now would read freed memory.
                counter.reset();
            });
        mpcabi::test::expectWithin([&client] { return client.stats().registrations == 0U; }, std::chrono::seconds{5},
                                   "the unregister starting");
        waited = !unregistered.load();
        fifthCall.open();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    // The unregister waited for the fifth call, and no later call ran the handler.
    EXPECT_TRUE(waited);
    EXPECT_EQ(callsAtReturn, 5);
    for (std::size_t index = 0U; index < results.size(); ++index)
    {
        EXPECT_EQ(results[index], (index < 5U) ? static_cast<std::int32_t>(index + 1U) : 0);
    }
    mpcabi::clearLastError();
}

TEST(RpcTeardown, ServerThreadsCallingBackWhileTheClientClosesAllGetClosed)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tdcloseall");
    std::atomic<int> disconnects{0};
    rpc::ServerOptions options = callbackOptions();
    options.onDisconnect = [&disconnects](rpc::ConnectionId, const rpc::ReleasedCallback*, std::size_t)
    { disconnects.fetch_add(1); };
    const rpc::Server server{endpoint.c_str(), functions(), options};
    rpc::Client client = rpc::connect(endpoint.c_str());
    mpcabi::test::Gate handlers;
    const OnFire callback = client.registerCallback<OnFire>("OnFire",
                                                            [&handlers](rpc::CallbackCall&, FireToken)
                                                            {
                                                                static_cast<void>(handlers.pass());
                                                                return 1;
                                                            });
    client.get<void (*)(OnFire)>("keepFire")(callback);
    std::array<Outcome, 4U> last{};
    {
        mpcabi::test::ThreadGroup group;
        const mpcabi::test::OpenOnExit openOnExit{handlers};
        for (Outcome& outcome : last)
        {
            group.spawn(
                [&outcome]
                {
                    for (int firing = 0; firing < 20; ++firing)
                    {
                        mpcabi::clearLastError();
                        outcome.result = gKeptFire.load()(FireToken{0});
                        outcome.code = static_cast<std::int32_t>(mpcabi::lastErrorCode());
                        if (outcome.result != 1)
                        {
                            return;
                        }
                    }
                });
        }
        // Each of the 4 server threads waits for a call of the handler on a callback thread of its own.
        EXPECT_TRUE(handlers.waitForArrivals(4, std::chrono::seconds{5}));
        group.spawn([&client] { client.close(); });
        mpcabi::test::expectWithin([&client] { return !client.isOpen(); }, std::chrono::seconds{5},
                                   "the close starting");
        handlers.open();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    for (const Outcome& outcome : last)
    {
        EXPECT_EQ(outcome.result, 0);
        EXPECT_EQ(outcome.code, static_cast<std::int32_t>(LastErrorCode::Closed));
    }
    mpcabi::test::expectWithin([&disconnects] { return disconnects.load() == 1; }, std::chrono::seconds{5},
                               "onDisconnect");
    EXPECT_EQ(disconnects.load(), 1);
    mpcabi::clearLastError();
}
