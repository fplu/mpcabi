// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Server start and connect through the accept thread and the watchers: endpoints, takeover, waiting for the listener,
// timeouts, a full listener, and the control-block validation end to end. Then the connection lifecycle: slots of dead
// claimants, connects that never attach or give up, server stop, client close, joins, and the outcome relay.

#include "support/transport_harness.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/connection.hpp>
#include <mpcabi/rpc/detail/control_block.hpp>
#include <mpcabi/rpc/detail/listener.hpp>
#include <mpcabi/rpc/detail/names.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/settings.hpp>
#include <mpcabi/rpc/detail/shared_layout.hpp>
#include <mpcabi/rpc/detail/test_hooks.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
    namespace rd = mpcabi::rpc::detail;
    using Clock = std::chrono::steady_clock;
    using mpcabi::detail::LastErrorCode;
    using mpcabi::test::AcceptedConnect;
    using mpcabi::test::acceptThroughTheListener;
    using mpcabi::test::ClientHolder;
    using mpcabi::test::connectClient;
    using mpcabi::test::expectFailure;
    using mpcabi::test::expectWithin;
    using mpcabi::test::ServerHolder;
    using mpcabi::test::TestServer;
    using mpcabi::test::TestServerHandler;
    using mpcabi::test::ThrewNothing;
    using mpcabi::test::ThrewRpcError;
    using mpcabi::test::ThrewTransportError;
    using mpcabi::test::Thrown;
    using mpcabi::test::thrownBy;
    using mpcabi::test::waitUntil;

    /// Bound of every wait for an asynchronous effect; generous, because other builds load the machine.
    constexpr std::chrono::seconds Patience{5};

    std::uint64_t publishedNonce(const rd::ListenerHeader& header)
    {
        std::uint64_t nonce = 0U;
        std::memcpy(&nonce, &header.object.fields.nonce, sizeof(nonce));
        return nonce;
    }

    std::shared_ptr<rd::ServerCore> startTestServer(const std::string& endpoint)
    {
        return rd::startServer(endpoint.c_str(), rd::ServerSettings{}, std::make_shared<TestServerHandler>());
    }

    /// controlBlockCreated hook: the server claims a larger MPCABI_MAX_FUNCTION_NAME_BYTES than this build.
    void raiseFunctionNameBytes(mpcabi::os::SharedMemory& controlBlock) noexcept
    {
        auto& header = *static_cast<rd::ControlBlockHeader*>(controlBlock.data());
        header.fields.wire.maxFunctionNameBytes += 8U;
    }

    /// controlBlockCreated hook: the server uses a stack size above this build's MPCABI_MAX_STACK_BYTES.
    void raiseStackBytes(mpcabi::os::SharedMemory& controlBlock) noexcept
    {
        auto& header = *static_cast<rd::ControlBlockHeader*>(controlBlock.data());
        header.fields.stackBytes = static_cast<std::uint32_t>(mpcabi::rpc::MaxStackBytes + 64U);
    }

    constexpr int BrokenState = static_cast<int>(rd::ConnectionState::Broken);
    constexpr int ClosedState = static_cast<int>(rd::ConnectionState::Closed);

    int stateOf(rd::ClientConnection& connection)
    {
        return static_cast<int>(rd::asConnection(connection).state());
    }

    /// Fails the test, naming `what` and the time it took, unless `elapsed` is below `bound`.
    void expectFaster(const Clock::duration elapsed, const Clock::duration bound, const std::string& what)
    {
        const auto milliseconds = [](const Clock::duration duration)
        { return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count()); };
        if (elapsed >= bound)
        {
            throw std::runtime_error{what + " took " + milliseconds(elapsed) + " ms, not under " + milliseconds(bound) +
                                     " ms"};
        }
    }

    /// Connect settings whose watcher probes the server only once a minute: on Linux every probe advances the
    /// outcome relay, which would hide a relay that missed a ring.
    rd::ConnectSettings slowProbeSettings()
    {
        rd::ConnectSettings settings{};
        settings.livenessPeriod = std::chrono::minutes{1};
        return settings;
    }

    /// A server without watchers, on a thread of its own: it starts the listener of an endpoint, accepts the first
    /// connect with a control block it creates and takes the server's liveness token of that connection, as N does.
    /// die() releases the token without closing anything, as a server process that dies does.
    class DyingServer final
    {
      public:
        explicit DyingServer(std::string endpoint) : endpoint_{std::move(endpoint)}
        {
            thread_ = std::thread{[this] { run(); }};
        }

        ~DyingServer() noexcept
        {
            die();
        }

        DyingServer(const DyingServer&) = delete;
        DyingServer& operator=(const DyingServer&) = delete;

        /// The token goes on the thread that took it; then that thread tears the listener down and ends.
        void die() noexcept
        {
            {
                const std::lock_guard<std::mutex> lock{mutex_};
                dying_ = true;
            }
            changed_.notify_all();
            if (thread_.joinable())
            {
                thread_.join();
            }
        }

      private:
        void run() noexcept
        {
            try
            {
                serve();
            }
            catch (...) // NOLINT(bugprone-empty-catch): the connect fails without an accept, and the test with it
            {
            }
        }

        bool dying()
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return dying_;
        }

        void serve()
        {
            const std::unique_ptr<rd::ListenerOwner> listener =
                rd::ListenerOwner::start(endpoint_.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
            std::optional<rd::ControlBlock> block;
            rd::ForkGuardedToken token{};
            const Clock::time_point limit = Clock::now() + Patience;
            while ((!block.has_value()) && (!dying()) && (Clock::now() < limit))
            {
                const rd::ListenerScan scan = listener->scan(Clock::now());
                for (std::uint32_t index = 0U; index < rd::ListenerSlotCount; ++index)
                {
                    const std::uint32_t observed = listener->slot(index).word.value.load();
                    rd::ListenerRequest request{};
                    if (((scan.requested & (std::uint64_t{1U} << index)) != 0U) &&
                        listener->beginServe(index, observed, request))
                    {
                        block.emplace(rd::ControlBlock::create(endpoint_.c_str(), listener->nonce(), 1U,
                                                               rd::ControlBlockLayout::compute(rd::ServerSettings{}),
                                                               rd::processRecord(), mpcabi::os::ObjectAccess{}));
                        token = rd::ForkGuardedToken{block->memory(), rd::ServerTokenRole};
                        static_cast<void>(listener->finishServe(index, observed, rd::ConnectRejectReason::None, 1U));
                        break;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            std::unique_lock<std::mutex> lock{mutex_};
            changed_.wait(lock, [this] { return dying_; });
            lock.unlock();
            token.reset();
            listener->teardown();
        }

        std::string endpoint_;
        std::mutex mutex_;
        std::condition_variable changed_;
        bool dying_ = false;
        std::thread thread_;
    };

    /// Waits on the relay of `connection`, as an initiator does, until it stops relaying or `timeout` passes. Returns
    /// whether the relay stopped. `waiting` turns true before the first wait.
    bool waitForTheRelayToStop(rd::Connection& connection, const std::chrono::milliseconds timeout,
                               std::atomic<bool>& waiting)
    {
        const Clock::time_point deadline = Clock::now() + timeout;
        rd::RelayView view = connection.relayView();
        waiting.store(true);
        while (view.relaying && (Clock::now() < deadline))
        {
            view = connection.waitForRelay(view.generation, deadline);
        }
        return !view.relaying;
    }
} // namespace

TEST(TransportConnect, ConnectsAndCloses)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cnbasic");
    TestServer server{endpoint};
    TestServerHandler& handler = server.handler();
    ClientHolder client{connectClient(endpoint)};
    EXPECT_TRUE(rd::isOpen(*client));
    // The connection was in the server's table before the client learned about it.
    EXPECT_EQ(server.stats().connections, 1U);
    EXPECT_EQ(handler.contexts.load(), 1);
    EXPECT_EQ(rd::asConnection(*client).connectionId(), 1U);
    EXPECT_EQ(rd::clientStats(*client).libraryThreads, 1U);
    EXPECT_TRUE(rd::firstConnectionContext(server.core()) != nullptr);
    // N saw the attach and runs onConnect with the client's record and its context.
    EXPECT_TRUE(waitUntil([&handler] { return handler.connects.load() == 1; }, Patience));
    EXPECT_EQ(handler.lastConnectionId.load(), 1U);
    EXPECT_EQ(handler.lastPeerProcessId.load(), rd::processRecord().processId);
    EXPECT_TRUE(handler.contextMatched.load());

    // close() joins M before it returns; N sees the close, runs onDisconnect and is reaped.
    rd::closeConnection(*client);
    EXPECT_FALSE(rd::isOpen(*client));
    EXPECT_EQ(rd::clientStats(*client).libraryThreads, 0U);
    rd::closeConnection(*client);
    EXPECT_TRUE(waitUntil([&server, &handler]
                          { return (handler.disconnects.load() == 1) && (server.stats().connections == 0U); },
                          Patience));
    EXPECT_TRUE(rd::firstConnectionContext(server.core()) == nullptr);

    // The next connection gets the next id. Stopping the server closes it: every N ran its close path before the
    // join returns, and the client's watcher sees the server's close.
    ClientHolder second{connectClient(endpoint)};
    EXPECT_EQ(rd::asConnection(*second).connectionId(), 2U);
    EXPECT_TRUE(waitUntil([&handler] { return handler.connects.load() == 2; }, Patience));
    server.release();
    EXPECT_EQ(handler.disconnects.load(), 2);
    EXPECT_TRUE(waitUntil([&second] { return !rd::isOpen(*second); }, Patience));
    second.close();
    EXPECT_EQ(rd::clientStats(*second).libraryThreads, 0U);
}

TEST(TransportConnect, RejectsInvalidEndpoints)
{
    const std::string tooLong(mpcabi::os::MaxObjectNameBytes, 'e');
    for (const char* const invalid : {static_cast<const char*>(nullptr), "", tooLong.c_str(), "bad/name", "with space"})
    {
        const Clock::time_point start = Clock::now();
        expectFailure(thrownBy([invalid] { static_cast<void>(rd::connect(invalid, rd::ConnectSettings{}, nullptr)); }),
                      ThrewRpcError, LastErrorCode::InvalidName, {"endpoint name is invalid"}, "connect");
        ServerHolder started;
        expectFailure(thrownBy(
                          [invalid, &started] {
                              started.reset(rd::startServer(invalid, rd::ServerSettings{},
                                                            std::make_shared<TestServerHandler>()));
                          }),
                      ThrewRpcError, LastErrorCode::InvalidName, {"endpoint name is invalid"}, "startServer");
        EXPECT_TRUE(started.get() == nullptr);
        // Nothing was waited for.
        EXPECT_TRUE((Clock::now() - start) < std::chrono::seconds{1});
    }
    EXPECT_EQ(static_cast<int>(mpcabi::detail::lastErrorCode()), static_cast<int>(LastErrorCode::InvalidName));
    mpcabi::detail::clearLastError();
}

TEST(TransportConnect, MaximumLengthEndpointConnects)
{
    // The longest valid endpoint, so every derived name and kernel object name has its longest form.
    std::string endpoint = mpcabi::test::uniqueEndpoint("cnlong");
    endpoint.resize(mpcabi::os::MaxObjectNameBytes - 1U, 'e');
    TestServer server{endpoint};
    ClientHolder client{connectClient(endpoint)};
    EXPECT_TRUE(rd::isOpen(*client));
    // "<endpoint>.<nonce>.k1"
    EXPECT_EQ(rd::asConnection(*client).controlBlock().name().size(), endpoint.size() + 1U + rd::NonceHexDigits + 3U);
    EXPECT_TRUE(waitUntil([&server] { return server.handler().connects.load() == 1; }, Patience));
    client.close();
    EXPECT_TRUE(waitUntil([&server] { return server.stats().connections == 0U; }, Patience));
}

TEST(TransportConnect, UsesTheServerStackBytes)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cnstack");
    rd::ServerSettings settings{};
    settings.stackBytes = 1000U;
    TestServer server{endpoint, settings};
    ClientHolder client{connectClient(endpoint)};
    // Rounded up to a multiple of 64 by the server; the client takes what the control block says.
    EXPECT_EQ(rd::negotiatedStackBytes(rd::asConnection(*client)), 1024U);
    EXPECT_EQ(rd::asConnection(*client).controlBlock().layout().linkBytes, rd::linkBytesFor(1024U));
}

TEST(TransportConnect, SecondServerOnALiveEndpointFails)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cnsecond");
    TestServer first{endpoint};
    ServerHolder second;
    const Clock::time_point start = Clock::now();
    expectFailure(thrownBy([&endpoint, &second] { second.reset(startTestServer(endpoint)); }), ThrewRpcError,
                  LastErrorCode::OsError, {"endpoint " + endpoint + " is in use by a live server"}, "a second server");
    EXPECT_TRUE(second.get() == nullptr);
    // A published listener is not waited for.
    EXPECT_TRUE((Clock::now() - start) < rd::ListenerStartGrace);

    // The failed start changed nothing: clients reach the first server.
    ClientHolder client{connectClient(endpoint)};
    EXPECT_TRUE(rd::isOpen(*client));
    EXPECT_EQ(first.stats().connections, 1U);
    mpcabi::detail::clearLastError();
}

TEST(TransportConnect, TwoServersStartingTogetherLeaveOneWinner)
{
    for (int iteration = 0; iteration < 3; ++iteration)
    {
        const std::string endpoint = mpcabi::test::uniqueEndpoint("cnrace");
        std::array<ServerHolder, 2U> servers;
        std::array<Thrown, 2U> outcomes{};
        mpcabi::test::StartBarrier barrier{2U};
        {
            // Each start runs on a thread of its own, and each server on its own accept thread.
            mpcabi::test::ThreadGroup group;
            for (std::size_t index = 0U; index < 2U; ++index)
            {
                group.spawn(
                    [&endpoint, &servers, &outcomes, &barrier, index]
                    {
                        barrier.arriveAndWait();
                        outcomes[index] =
                            thrownBy([&endpoint, &servers, index] { servers[index].reset(startTestServer(endpoint)); });
                    });
            }
            group.joinAll();
            mpcabi::test::expectNoWorkerFailure(group);
        }
        const bool firstWon = servers[0].get() != nullptr;
        const bool secondWon = servers[1].get() != nullptr;
        EXPECT_TRUE(firstWon != secondWon);
        const std::size_t loser = firstWon ? 1U : 0U;
        expectFailure(outcomes[loser], ThrewRpcError, LastErrorCode::OsError, {"is in use by a live server"},
                      "the start that lost");

        ClientHolder client{connectClient(endpoint)};
        EXPECT_TRUE(rd::isOpen(*client));
        EXPECT_EQ(rd::serverStats(*servers[1U - loser].get()).connections, 1U);
    }
    mpcabi::detail::clearLastError();
}

TEST(TransportConnect, StalledCreatorLosesWithoutRemovingTheWinnersName)
{
    // A creator stalls between creating the listener and taking its owner token. The other start waits out the grace
    // period, takes the unpublished object over and keeps running; the creator then finds the token held.
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cnstalled");
    const std::size_t leakedBefore = rd::leakedBoxCount();
    const mpcabi::test::ScopedTestHook<rd::TestHooks::AfterListenerCreated> hook{rd::TestHooks::afterListenerCreated,
                                                                                 &mpcabi::test::stallListenerStartOnce};
    ServerHolder stalled;
    Thrown stalledOutcome{ThrewNothing, -1, std::string{}};
    mpcabi::test::ThreadGroup group;
    mpcabi::test::ListenerStall stall;
    group.spawn([&endpoint, &stalled, &stalledOutcome]
                { stalledOutcome = thrownBy([&endpoint, &stalled] { stalled.reset(startTestServer(endpoint)); }); });
    EXPECT_TRUE(stall.waitStalled());

    const Clock::time_point start = Clock::now();
    TestServer winner{endpoint};
    EXPECT_TRUE((Clock::now() - start) >= (rd::ListenerStartGrace - std::chrono::milliseconds{20}));
    stall.release();
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);

    // The creator failed and leaked its creating handle, which would have removed the name the winner uses.
    expectFailure(stalledOutcome, ThrewRpcError, LastErrorCode::OsError,
                  {"endpoint " + endpoint + " is in use by a live server"}, "the stalled creator");
    EXPECT_TRUE(stalled.get() == nullptr);
    EXPECT_EQ(rd::leakedBoxCount(), leakedBefore + 1U);

    // Clients still find the winner by name.
    ClientHolder client{connectClient(endpoint)};
    EXPECT_TRUE(rd::isOpen(*client));
    EXPECT_EQ(winner.stats().connections, 1U);
    mpcabi::detail::clearLastError();
}

TEST(TransportConnect, TakesOverAListenerLeftByADeadOwner)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cntakeover");
    constexpr std::uint64_t staleNonce = 0x7766554433221100ULL;
    // Declared before the server, so that it is destroyed after it.
    const mpcabi::os::SharedMemory stale = mpcabi::test::createStaleListener(endpoint, staleNonce);
    const auto& header = *static_cast<const rd::ListenerHeader*>(stale.data());

    const Clock::time_point start = Clock::now();
    TestServer server{endpoint};
    // A published object whose owner token is free is taken over at once.
    EXPECT_TRUE((Clock::now() - start) < rd::ListenerStartGrace);
    const std::uint64_t nonce = publishedNonce(header);
    EXPECT_TRUE((nonce != staleNonce) && (nonce != 0U));
    EXPECT_EQ(header.object.magic.load(), rd::ObjectMagic);
    {
        ClientHolder client{connectClient(endpoint)};
        EXPECT_TRUE(rd::isOpen(*client));
        EXPECT_EQ(rd::asConnection(*client).nonce(), nonce);
        EXPECT_TRUE(waitUntil([&server] { return server.handler().connects.load() == 1; }, Patience));
    }
    // The stopped server unpublishes the object it took over.
    server.release();
    EXPECT_EQ(header.object.magic.load(), 0U);
}

TEST(TransportConnect, ConnectWhoseSlotATakeoverRevokesStartsOver)
{
#if defined(_WIN32)
    std::cout << "Windows: the revoked client sleeps on the earlier incarnation's event and fails at its deadline\n";
#else
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cnrevoked");
    // Declared before the server, so that it is destroyed after it.
    mpcabi::os::SharedMemory stale = mpcabi::test::createStaleListener(endpoint, 0x0123456789ABCDEFULL);
    const auto& header = *static_cast<const rd::ListenerHeader*>(stale.data());
    ClientHolder client;
    Thrown outcome{ThrewNothing, -1, std::string{}};
    mpcabi::test::ThreadGroup group;
    group.spawn(
        [&endpoint, &client, &outcome]
        {
            rd::ConnectSettings settings{};
            settings.handshakeTimeout = std::chrono::seconds{10};
            outcome = thrownBy([&endpoint, &client, &settings] { client.reset(connectClient(endpoint, settings)); });
        });
    // Nobody answers the request on the listener of the dead owner.
    expectWithin([&stale] { return mpcabi::test::listenerSlotsIn(stale, rd::ListenerSlotState::Requested) == 1U; },
                 Patience, "the request on the stale listener");
    // The takeover revokes the waiting client's slot and wakes it; the client starts over with the new listener.
    const Clock::time_point start = Clock::now();
    TestServer server{endpoint};
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);
    mpcabi::test::expectNothingThrown(outcome, "a connect whose slot a takeover revoked");
    EXPECT_TRUE((Clock::now() - start) < Patience);
    EXPECT_EQ(rd::asConnection(*client).nonce(), publishedNonce(header));
    EXPECT_TRUE(waitUntil([&server] { return server.handler().connects.load() == 1; }, Patience));
#endif
}

TEST(TransportConnect, WaitsForTheListenerToAppear)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cnwait");
    ClientHolder client;
    Thrown outcome{ThrewNothing, -1, std::string{}};
    std::atomic<Clock::rep> startedAt{0};
    std::atomic<Clock::rep> endedAt{0};
    mpcabi::test::ThreadGroup group;
    group.spawn(
        [&endpoint, &client, &outcome, &startedAt, &endedAt]
        {
            rd::ConnectSettings settings{};
            settings.handshakeTimeout = std::chrono::seconds{10};
            startedAt.store(Clock::now().time_since_epoch().count());
            outcome = thrownBy([&endpoint, &client, &settings] { client.reset(connectClient(endpoint, settings)); });
            endedAt.store(Clock::now().time_since_epoch().count());
        });
    EXPECT_TRUE(waitUntil([&startedAt] { return startedAt.load() != 0; }, Patience));
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    const TestServer server{endpoint};
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);

    mpcabi::test::expectNothingThrown(outcome, "a connect that waited for the listener");
    EXPECT_TRUE(rd::isOpen(*client));
    const Clock::duration waited{endedAt.load() - startedAt.load()};
    EXPECT_TRUE(waited >= std::chrono::milliseconds{100});
    EXPECT_TRUE(waited < std::chrono::seconds{10});
}

TEST(TransportConnect, TimesOutWithoutAServer)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cnnone");
    rd::ConnectSettings settings{};
    settings.handshakeTimeout = std::chrono::milliseconds{100};
    const Clock::time_point start = Clock::now();
    expectFailure(thrownBy([&endpoint, &settings] { static_cast<void>(connectClient(endpoint, settings)); }),
                  ThrewTransportError, LastErrorCode::Timeout, {"no listener of endpoint " + endpoint},
                  "a connect without a server");
    const Clock::duration elapsed = Clock::now() - start;
    EXPECT_TRUE(elapsed >= std::chrono::milliseconds{100});
    EXPECT_TRUE(elapsed < std::chrono::milliseconds{300});
    EXPECT_EQ(static_cast<int>(mpcabi::detail::lastErrorCode()), static_cast<int>(LastErrorCode::Timeout));
    mpcabi::detail::clearLastError();
}

TEST(TransportConnect, FailsAtOnceWhenTheListenerIsFull)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cnfull");
    rd::ServerSettings serverSettings{};
    serverSettings.livenessPeriod = std::chrono::milliseconds{100};
    TestServer server{endpoint, serverSettings};
    mpcabi::os::SharedMemory listener = mpcabi::test::mapListener(endpoint);
    const auto& header = *static_cast<const rd::ListenerHeader*>(listener.data());
    mpcabi::test::ClaimantHelper claimants{listener, mpcabi::test::everyListenerSlot(), true};
    EXPECT_EQ(claimants.held(), rd::ListenerSlotCount);

    const std::uint32_t rung = header.doorbell.word.value.load();
    const Clock::time_point start = Clock::now();
    expectFailure(thrownBy([&endpoint] { static_cast<void>(connectClient(endpoint)); }), ThrewRpcError,
                  LastErrorCode::Exhausted, {"all 64 listener slots of endpoint " + endpoint + " are busy; retry"},
                  "a full listener");
    EXPECT_TRUE((Clock::now() - start) < std::chrono::milliseconds{100});
    // The connect rang, so the accept thread watches the busy slots and probes their claimants.
    EXPECT_TRUE(header.doorbell.word.value.load() != rung);

    // Once the claimants are gone, the accept thread reclaims their slots at its next probe.
    claimants.release();
    const Clock::time_point retried = Clock::now();
    ClientHolder client{mpcabi::test::connectWithRetry(endpoint, rd::ConnectSettings{}, std::chrono::seconds{3})};
    EXPECT_TRUE(rd::isOpen(*client));
    EXPECT_TRUE((Clock::now() - retried) < std::chrono::seconds{3});
    mpcabi::detail::clearLastError();
}

TEST(TransportConnect, WireValueMismatchFailsTheConnect)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cnwire");
    TestServer server{endpoint};
    {
        const mpcabi::test::ScopedTestHook<rd::TestHooks::ControlBlockCreated> hook{rd::TestHooks::controlBlockCreated,
                                                                                    &raiseFunctionNameBytes};
        const std::string client = std::to_string(mpcabi::rpc::MaxFunctionNameBytes);
        const std::string served = std::to_string(mpcabi::rpc::MaxFunctionNameBytes + 8U);
        expectFailure(thrownBy([&endpoint] { static_cast<void>(connectClient(endpoint)); }), ThrewTransportError,
                      LastErrorCode::ProtocolMismatch,
                      {"MPCABI_MAX_FUNCTION_NAME_BYTES: server " + served + ", client " + client},
                      "a wire value mismatch");
    }
    // The failed open abandoned the attach and rang N, which closes the connection; the accept thread reaps it.
    EXPECT_TRUE(waitUntil([&server] { return server.stats().connections == 0U; }, Patience));
    EXPECT_EQ(server.handler().connects.load(), 0);

    // Without the change the next connect succeeds.
    ClientHolder client{connectClient(endpoint)};
    EXPECT_TRUE(rd::isOpen(*client));
    mpcabi::detail::clearLastError();
}

TEST(TransportConnect, ClientRefusesAStackAboveItsBound)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cnbound");
    TestServer server{endpoint};
    {
        const mpcabi::test::ScopedTestHook<rd::TestHooks::ControlBlockCreated> hook{rd::TestHooks::controlBlockCreated,
                                                                                    &raiseStackBytes};
        expectFailure(thrownBy([&endpoint] { static_cast<void>(connectClient(endpoint)); }), ThrewTransportError,
                      LastErrorCode::ProtocolMismatch,
                      {"MPCABI_MAX_STACK_BYTES", "client bound " + std::to_string(mpcabi::rpc::MaxStackBytes)},
                      "a stack above the client's bound");
    }
    EXPECT_TRUE(waitUntil([&server] { return server.stats().connections == 0U; }, Patience));
    EXPECT_EQ(server.handler().connects.load(), 0);
    ClientHolder client{connectClient(endpoint)};
    EXPECT_TRUE(rd::isOpen(*client));
    mpcabi::detail::clearLastError();
}

TEST(TransportLifecycle, ReclaimsSlotsOfDeadClaimants)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcreclaim");
    rd::ServerSettings serverSettings{};
    serverSettings.livenessPeriod = std::chrono::milliseconds{50};
    TestServer server{endpoint, serverSettings};
    mpcabi::os::SharedMemory listener = mpcabi::test::mapListener(endpoint);
    {
        // The claimants claim every slot without ringing the doorbell, then die: their tokens go, their slots stay.
        mpcabi::test::ClaimantHelper claimants{listener, mpcabi::test::everyListenerSlot(), true};
        EXPECT_EQ(claimants.held(), rd::ListenerSlotCount);
        claimants.release();
    }
    EXPECT_EQ(mpcabi::test::listenerSlotsIn(listener, rd::ListenerSlotState::Claimed), rd::ListenerSlotCount);

    // The first connect finds every slot busy and rings, so the accept thread watches the slots, probes their
    // claimant tokens at its next liveness tick and reclaims the slots whose token is free.
    const Clock::time_point start = Clock::now();
    ClientHolder client{mpcabi::test::connectWithRetry(endpoint, rd::ConnectSettings{}, std::chrono::seconds{1})};
    expectFaster(Clock::now() - start, std::chrono::seconds{1}, "connecting after the claimants died");
    EXPECT_TRUE(rd::isOpen(*client));
    // Every slot is Free again; the connect gave its own slot back.
    EXPECT_EQ(mpcabi::test::listenerSlotsIn(listener, rd::ListenerSlotState::Free), rd::ListenerSlotCount);
    mpcabi::detail::clearLastError();
}

TEST(TransportLifecycle, AbandonsAConnectionThatNeverAttaches)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcnoattach");
    rd::ServerSettings serverSettings{};
    serverSettings.handshakeTimeout = std::chrono::milliseconds{200};
    TestServer server{endpoint, serverSettings};
    TestServerHandler& handler = server.handler();

    // A client that gets Accepted through the listener and never opens its control block.
    const AcceptedConnect accepted = acceptThroughTheListener(endpoint);
    const std::uint64_t nonce = accepted.nonce;
    const std::uint32_t connectionId = accepted.connectionId;
    EXPECT_EQ(connectionId, 1U);

    // N gives the attach up at its deadline and closes the connection, which the accept thread reaps.
    expectWithin([&server] { return server.stats().connections == 0U; }, std::chrono::seconds{1},
                 "reaping the connection that never attached");
    EXPECT_EQ(handler.contexts.load(), 1);
    EXPECT_EQ(handler.connects.load(), 0);
    EXPECT_EQ(handler.disconnects.load(), 0);
    // Nothing of the connection is left to open.
    const auto openFails = [&endpoint, nonce, connectionId]
    {
        return thrownBy(
                   [&endpoint, nonce, connectionId] {
                       static_cast<void>(
                           rd::ControlBlock::open(endpoint.c_str(), nonce, connectionId, mpcabi::os::ObjectAccess{}));
                   })
                   .kind == ThrewRpcError;
    };
    expectWithin(openFails, Patience, "removing the control block");

    // The server goes on serving clients.
    ClientHolder client{connectClient(endpoint)};
    EXPECT_EQ(rd::asConnection(*client).connectionId(), 2U);
    mpcabi::detail::clearLastError();
}

TEST(TransportLifecycle, CancelledConnectLeavesNoConnection)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lccancel");
    TestServer server{endpoint};
    TestServerHandler& handler = server.handler();
    Thrown outcome{ThrewNothing, -1, std::string{}};
    mpcabi::test::ThreadGroup group;
    mpcabi::test::AcceptStall stall;
    group.spawn(
        [&endpoint, &outcome]
        {
            // Long enough for the accept thread to reach the stall first on a loaded machine.
            rd::ConnectSettings settings{};
            settings.handshakeTimeout = std::chrono::seconds{1};
            outcome = thrownBy([&endpoint, &settings] { static_cast<void>(connectClient(endpoint, settings)); });
        });
    // The accept thread created the connection and started N, then stalls before publishing Accepted; the client
    // gives up at its handshake timeout meanwhile.
    const bool stalled = stall.waitStalled();
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);
    EXPECT_TRUE(stalled);
    expectFailure(outcome, ThrewTransportError, LastErrorCode::Timeout,
                  {"did not answer the connect request within the handshake timeout"}, "the cancelled connect");
    EXPECT_EQ(server.stats().connections, 1U);

    // The accept thread finds the request cancelled and abandons the connection; N closes it and is reaped.
    stall.release();
    expectWithin([&server] { return server.stats().connections == 0U; }, std::chrono::seconds{1},
                 "reaping the cancelled connection");
    EXPECT_EQ(handler.contexts.load(), 1);
    EXPECT_EQ(handler.connects.load(), 0);
    EXPECT_EQ(handler.disconnects.load(), 0);

    ClientHolder client{connectClient(endpoint)};
    EXPECT_TRUE(rd::isOpen(*client));
}

TEST(TransportLifecycle, StoppingServerRejectsAPendingConnect)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcpending");
    TestServer server{endpoint};
    mpcabi::os::SharedMemory listener = mpcabi::test::mapListener(endpoint);
    std::array<Thrown, 2U> outcomes{};
    std::atomic<Clock::rep> rejectedAt{0};
    mpcabi::test::ThreadGroup group;
    mpcabi::test::AcceptStall stall;
    // The accept thread stalls in the first connect, after creating its connection and before publishing Accepted.
    group.spawn([&endpoint, &outcomes]
                { outcomes[0] = thrownBy([&endpoint] { static_cast<void>(connectClient(endpoint)); }); });
    const bool stalled = stall.waitStalled();
    // The second connect's request waits in the listener meanwhile.
    group.spawn(
        [&endpoint, &outcomes, &rejectedAt]
        {
            outcomes[1] = thrownBy([&endpoint] { static_cast<void>(connectClient(endpoint)); });
            rejectedAt.store(Clock::now().time_since_epoch().count());
        });
    const bool pending = waitUntil(
        [&listener] { return mpcabi::test::listenerSlotsIn(listener, rd::ListenerSlotState::Requested) == 1U; },
        Patience);
    const Clock::time_point stopped = Clock::now();
    rd::requestServerStop(server.core());
    stall.release();
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);
    EXPECT_TRUE(stalled);
    EXPECT_TRUE(pending);

    // The pending request is rejected at once, and so is the one whose connection was being created at the stop.
    expectFailure(outcomes[1], ThrewTransportError, LastErrorCode::Closed, {"is stopping"}, "the pending connect");
    expectFaster(Clock::duration{rejectedAt.load()} - stopped.time_since_epoch(), std::chrono::milliseconds{500},
                 "rejecting the pending connect");
    expectFailure(outcomes[0], ThrewTransportError, LastErrorCode::Closed, {"is stopping"},
                  "the connect being accepted");
    mpcabi::test::expectNothingThrown(thrownBy([&server] { rd::joinServer(server.core()); }), "joining the server");
    EXPECT_EQ(server.stats().connections, 0U);
    EXPECT_EQ(server.handler().connects.load(), 0);
}

TEST(TransportLifecycle, ServerStopClosesTheClient)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcstop");
    constexpr std::chrono::milliseconds period{500};
    rd::ServerSettings serverSettings{};
    serverSettings.livenessPeriod = period;
    TestServer server{endpoint, serverSettings};
    rd::ConnectSettings connectSettings{};
    connectSettings.livenessPeriod = period;
    ClientHolder client{connectClient(endpoint, connectSettings)};
    expectWithin([&server] { return server.handler().connects.load() == 1; }, Patience, "onConnect");

    // N closes the connection and sets the close bit of the client doorbell; M turns the connection Broken.
    rd::requestServerStop(server.core());
    expectWithin([&client] { return !rd::isOpen(*client); }, 2 * period, "the client seeing the stop");
    EXPECT_EQ(stateOf(*client), BrokenState);
    mpcabi::test::expectNothingThrown(thrownBy([&server] { rd::joinServer(server.core()); }), "joining the server");
    EXPECT_EQ(server.handler().disconnects.load(), 1);
    EXPECT_EQ(server.stats().connections, 0U);
}

TEST(TransportLifecycle, ServerClosesTheConnectionOfAClientThatDied)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcclientdied");
    rd::ServerSettings serverSettings{};
    serverSettings.livenessPeriod = std::chrono::milliseconds{50};
    TestServer server{endpoint, serverSettings};
    TestServerHandler& handler = server.handler();

    // A client without a watcher attaches by hand; a helper thread holds its liveness token, as M would.
    const AcceptedConnect accepted = acceptThroughTheListener(endpoint);
    rd::ControlBlock block =
        rd::ControlBlock::open(endpoint.c_str(), accepted.nonce, accepted.connectionId, mpcabi::os::ObjectAccess{});
    mpcabi::test::TokenHolder clientToken{block.memory(), rd::ClientTokenRole};
    EXPECT_TRUE(clientToken.held());
    block.header().attach.client = rd::processRecord();
    std::uint32_t pending = static_cast<std::uint32_t>(rd::AttachState::Pending);
    EXPECT_TRUE(block.header().attach.state.compare_exchange_strong(
        pending, static_cast<std::uint32_t>(rd::AttachState::Attached)));
    static_cast<void>(rd::ringDoorbell(block.serverDoorbell()));
    expectWithin([&handler] { return handler.connects.load() == 1; }, Patience, "onConnect");

    // The client dies: its token goes, and nothing sets the close bit. N sees the death within a liveness period on
    // Linux and at once on Windows, then runs its close path and is reaped.
    clientToken.release();
    expectWithin([&server, &handler]
                 { return (handler.disconnects.load() == 1) && (server.stats().connections == 0U); },
                 std::chrono::seconds{1}, "closing the connection of the dead client");
    // The close path told the client side that the server closed the connection.
    EXPECT_TRUE((block.clientDoorbell().value().load() & rd::DoorbellClosed) != 0U);
}

TEST(TransportLifecycle, ClientBreaksTheConnectionOfAServerThatDied)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcserverdied");
    DyingServer server{endpoint};
    rd::ConnectSettings settings{};
    settings.livenessPeriod = std::chrono::milliseconds{50};
    ClientHolder client{connectClient(endpoint, settings)};
    EXPECT_TRUE(rd::isOpen(*client));

    // The server dies: its token goes, and nothing sets the close bit of the client doorbell. M sees the death within
    // a liveness period on Linux and at once on Windows, and turns the connection Broken.
    server.die();
    expectWithin([&client] { return !rd::isOpen(*client); }, std::chrono::seconds{1},
                 "the client seeing the server's death");
    EXPECT_EQ(stateOf(*client), BrokenState);
    expectWithin([&client] { return !rd::asConnection(*client).relayView().relaying; }, Patience, "the relay stopping");
    client.close();
    EXPECT_EQ(stateOf(*client), ClosedState);
    EXPECT_EQ(rd::clientStats(*client).libraryThreads, 0U);
}

TEST(TransportLifecycle, ClientCloseReleasesTheServerConnection)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcclose");
    TestServer server{endpoint};
    TestServerHandler& handler = server.handler();
    ClientHolder first{connectClient(endpoint)};
    ClientHolder second{connectClient(endpoint)};
    expectWithin([&handler] { return handler.connects.load() == 2; }, Patience, "onConnect of both clients");
    EXPECT_EQ(server.stats().connections, 2U);

    // N of the first connection sees the close bit, runs onDisconnect and is reaped; the second one stays.
    first.close();
    EXPECT_EQ(stateOf(*first), ClosedState);
    EXPECT_EQ(rd::clientStats(*first).libraryThreads, 0U);
    expectWithin([&server, &handler]
                 { return (handler.disconnects.load() == 1) && (server.stats().connections == 1U); }, Patience,
                 "releasing the first connection");
    EXPECT_TRUE(rd::isOpen(*second));
    const std::shared_ptr<void> context = rd::firstConnectionContext(server.core());
    EXPECT_TRUE(context != nullptr);
    EXPECT_EQ(*static_cast<const std::uint32_t*>(context.get()), rd::asConnection(*second).connectionId());

    second.close();
    expectWithin([&server, &handler]
                 { return (handler.disconnects.load() == 2) && (server.stats().connections == 0U); }, Patience,
                 "releasing the second connection");
    EXPECT_TRUE(rd::firstConnectionContext(server.core()) == nullptr);
}

TEST(TransportLifecycle, CloseAfterTheServerStoppedJoinsTheWatcher)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcbroken");
    TestServer server{endpoint};
    ClientHolder client{connectClient(endpoint)};
    expectWithin([&server] { return server.handler().connects.load() == 1; }, Patience, "onConnect");
    server.release();
    expectWithin([&client] { return !rd::isOpen(*client); }, Patience, "the client seeing the stop");

    // M ended on its own: the connection is Broken, and M counts until close() joins it.
    EXPECT_EQ(stateOf(*client), BrokenState);
    EXPECT_EQ(rd::clientStats(*client).libraryThreads, 1U);
    const Clock::time_point start = Clock::now();
    rd::closeConnection(*client);
    expectFaster(Clock::now() - start, std::chrono::milliseconds{500}, "closing the broken connection");
    EXPECT_EQ(stateOf(*client), ClosedState);
    EXPECT_EQ(rd::clientStats(*client).libraryThreads, 0U);
    rd::closeConnection(*client);
    EXPECT_EQ(stateOf(*client), ClosedState);
}

TEST(TransportLifecycle, RequestStopFromSeveralThreads)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcstops");
    TestServer server{endpoint};
    ClientHolder client{connectClient(endpoint)};
    expectWithin([&server] { return server.handler().connects.load() == 1; }, Patience, "onConnect");
    rd::ServerCore& core = server.core();
    {
        mpcabi::test::ThreadGroup group;
        mpcabi::test::StartBarrier barrier{4U};
        for (int worker = 0; worker < 4; ++worker)
        {
            group.spawn(
                [&core, &barrier]
                {
                    barrier.arriveAndWait();
                    for (int request = 0; request < 16; ++request)
                    {
                        rd::requestServerStop(core);
                    }
                });
        }
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    mpcabi::test::expectNothingThrown(thrownBy([&core] { rd::joinServer(core); }), "joining the server");
    EXPECT_EQ(server.handler().disconnects.load(), 1);
    EXPECT_EQ(server.stats().connections, 0U);
    expectWithin([&client] { return !rd::isOpen(*client); }, Patience, "the client seeing the stop");
}

TEST(TransportLifecycle, JoinServerIsIdempotentAndConcurrent)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcjoin");
    TestServer server{endpoint};
    rd::ServerCore& core = server.core();
    std::array<Thrown, 2U> joins{};
    std::atomic<int> returned{0};
    int returnedBeforeStop = -1;
    {
        mpcabi::test::ThreadGroup group;
        const mpcabi::test::StopServerOnExit stopOnExit{core};
        mpcabi::test::StartBarrier barrier{3U};
        for (std::size_t index = 0U; index < 2U; ++index)
        {
            group.spawn(
                [&core, &joins, &returned, &barrier, index]
                {
                    barrier.arriveAndWait();
                    joins[index] = thrownBy([&core] { rd::joinServer(core); });
                    returned.fetch_add(1);
                });
        }
        barrier.arriveAndWait();
        // Both joins wait while the server runs: one joins the accept thread, the other waits for that join.
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        returnedBeforeStop = returned.load();
        rd::requestServerStop(core);
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(returnedBeforeStop, 0);
    mpcabi::test::expectNothingThrown(joins[0], "the first concurrent join");
    mpcabi::test::expectNothingThrown(joins[1], "the second concurrent join");

    // A later join and releaseServer return at once.
    const Clock::time_point start = Clock::now();
    mpcabi::test::expectNothingThrown(thrownBy([&core] { rd::joinServer(core); }), "a later join");
    server.release();
    expectFaster(Clock::now() - start, std::chrono::milliseconds{500}, "a later join and releaseServer");
}

TEST(TransportLifecycle, ConcurrentCloseIsIdempotent)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lccloses");
    TestServer server{endpoint};
    ClientHolder client{connectClient(endpoint)};
    expectWithin([&server] { return server.handler().connects.load() == 1; }, Patience, "onConnect");
    rd::ClientConnection& connection = *client;
    {
        mpcabi::test::ThreadGroup group;
        mpcabi::test::StartBarrier barrier{4U};
        for (int worker = 0; worker < 4; ++worker)
        {
            group.spawn(
                [&connection, &barrier, &group]
                {
                    barrier.arriveAndWait();
                    rd::closeConnection(connection);
                    // A caller that finds the close running waits until it finished.
                    group.check(rd::asConnection(connection).state() == rd::ConnectionState::Closed,
                                "closeConnection returned before the connection was closed");
                });
        }
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_FALSE(rd::isOpen(connection));
    EXPECT_EQ(rd::clientStats(connection).libraryThreads, 0U);
    expectWithin([&server] { return server.stats().connections == 0U; }, Patience, "releasing the server connection");
    EXPECT_EQ(server.handler().disconnects.load(), 1);
}

TEST(TransportLifecycle, OutcomeRelayFollowsEveryRingAndStopsWithItsWatcher)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcrelay");
    TestServer server{endpoint};
    ClientHolder closed{connectClient(endpoint, slowProbeSettings())};
    ClientHolder broken{connectClient(endpoint, slowProbeSettings())};
    rd::Connection& connection = rd::asConnection(*closed);

    // An initiator waits for 16 outcomes in turn. The test publishes each one, then rings the client doorbell, as
    // the server's watcher does once it wrote a request outcome. Every wait must end with a new generation.
    std::atomic<std::uint32_t> published{0U};
    std::atomic<std::uint32_t> observed{0U};
    {
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [&connection, &published, &observed, &group]
            {
                for (std::uint32_t outcome = 1U; outcome <= 16U; ++outcome)
                {
                    for (;;)
                    {
                        // The view comes first: an outcome the check below misses is rung after it.
                        const rd::RelayView view = connection.relayView();
                        if (published.load() >= outcome)
                        {
                            observed.store(outcome);
                            break;
                        }
                        const rd::RelayView woken =
                            connection.waitForRelay(view.generation, Clock::now() + std::chrono::seconds{2});
                        if ((!woken.relaying) || (woken.generation == view.generation))
                        {
                            group.fail("outcome " + std::to_string(outcome) + " was not relayed");
                            return;
                        }
                    }
                }
            });
        for (std::uint32_t outcome = 1U; outcome <= 16U; ++outcome)
        {
            if (!waitUntil([&observed, outcome] { return observed.load() == (outcome - 1U); }, Patience))
            {
                break;
            }
            published.store(outcome);
            static_cast<void>(rd::ringDoorbell(connection.controlBlock().clientDoorbell()));
        }
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(observed.load(), 16U);

    // A waiting initiator is let go when its connection closes, and when the server stops.
    for (ClientHolder* const holder : {&closed, &broken})
    {
        rd::Connection& waitedOn = rd::asConnection(**holder);
        std::atomic<bool> waiting{false};
        std::atomic<bool> stopped{false};
        {
            mpcabi::test::ThreadGroup group;
            group.spawn([&waitedOn, &waiting, &stopped]
                        { stopped.store(waitForTheRelayToStop(waitedOn, Patience, waiting)); });
            static_cast<void>(waitUntil([&waiting] { return waiting.load(); }, Patience));
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
            if (holder == &closed)
            {
                holder->close();
            }
            else
            {
                server.release();
            }
            group.joinAll();
            mpcabi::test::expectNoWorkerFailure(group);
        }
        EXPECT_TRUE(stopped.load());
        EXPECT_FALSE(waitedOn.relayView().relaying);
    }
    EXPECT_EQ(stateOf(*closed), ClosedState);
    EXPECT_EQ(stateOf(*broken), BrokenState);
}
