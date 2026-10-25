// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The transport across processes: a claimant, a client and a server killed, callback threads idle when their server
// died, a takeover after a crash, fork by a client and by hooks, a stop from a server function, and owners of a
// connection and a server in thread_locals. The peers run tests/transport_peer.cpp, whose path is the program's only
// argument.

#include "support/process.hpp"
#include "support/sanitizer.hpp"
#include "support/shared_memory_cleanup.hpp"
#include "support/test_main.hpp"
#include "support/transport_harness.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/settings.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
    namespace rd = mpcabi::rpc::detail;
    using Clock = std::chrono::steady_clock;
    using mpcabi::detail::LastErrorCode;
    using mpcabi::test::ClientHolder;
    using mpcabi::test::invoke;
    using mpcabi::test::ProcessResult;

    std::string gPeer;

    /// Liveness period of the server peers, and of the clients that watch them.
    constexpr std::chrono::milliseconds LivenessPeriod{250};

    /// Bound of every wait for an asynchronous effect; generous, because other builds load the machine.
    constexpr std::chrono::seconds Patience{5};

    std::chrono::milliseconds processTimeout() noexcept
    {
#if defined(MPCABI_TEST_SANITIZER_BUILD)
        return std::chrono::milliseconds{60000};
#else
        return std::chrono::milliseconds{20000};
#endif
    }

    std::string milliseconds(const Clock::duration duration)
    {
        return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
    }

    /// Fails the test, naming `what` and the time it took, unless `elapsed` is below `bound`.
    void expectFaster(const Clock::duration elapsed, const Clock::duration bound, const std::string& what)
    {
        if (elapsed >= bound)
        {
            throw std::runtime_error{what + " took " + milliseconds(elapsed) + " ms, not under " + milliseconds(bound) +
                                     " ms"};
        }
    }

    /// Fails the test, naming `what`, unless the process exited with `code`.
    void expectExit(const ProcessResult& result, const int code, const std::string& what)
    {
        if (!result.exited)
        {
            throw std::runtime_error{what + " did not exit in time"};
        }
        if (result.exitCode != code)
        {
            throw std::runtime_error{what + " exited with " + std::to_string(result.exitCode) + ", not " +
                                     std::to_string(code)};
        }
    }

    /// Runs the peer with `arguments` until it exits; ends it after processTimeout().
    ProcessResult runPeer(const std::vector<std::string>& arguments)
    {
        mpcabi::test::ChildProcess process{gPeer, arguments};
        return process.waitForExit(processTimeout());
    }

    /// Waits until a server on `endpoint` accepts a connection. On Windows a connect that a takeover of the listener
    /// revokes fails with TransportError Timeout at its deadline and is made again.
    void waitUntilListening(const std::string& endpoint)
    {
        rd::ConnectSettings settings{};
        settings.handshakeTimeout = std::chrono::milliseconds{500};
        const Clock::time_point deadline = Clock::now() + Patience;
        for (;;)
        {
            try
            {
                const ClientHolder client{mpcabi::test::connectClient(endpoint, settings)};
                return;
            }
            catch (const mpcabi::rpc::TransportError& error)
            {
                if ((error.code() != LastErrorCode::Timeout) || (Clock::now() >= deadline))
                {
                    throw;
                }
            }
        }
    }

    /// Removes, when the test ends, the objects of `endpoint` that killed peers left in /dev/shm. Declare it before
    /// the peers.
    class LeftoverCleanup final
    {
      public:
        explicit LeftoverCleanup(const std::string& endpoint) : prefix_{endpoint + "."} {}

        ~LeftoverCleanup() noexcept
        {
            mpcabi::test::unlinkSharedMemoryObjectsWithPrefix(prefix_);
        }

        LeftoverCleanup(const LeftoverCleanup&) = delete;
        LeftoverCleanup& operator=(const LeftoverCleanup&) = delete;

      private:
        std::string prefix_;
    };

    /// A server peer on `endpoint` with LivenessPeriod; the destructor ends a peer that still runs.
    class ServerPeer final
    {
      public:
        explicit ServerPeer(const std::string& endpoint)
            : endpoint_{endpoint}, process_{gPeer, {"server", endpoint, std::to_string(LivenessPeriod.count())}}
        {
        }

        /// Kills the peer without reaping it.
        void kill() noexcept
        {
            process_.kill();
        }

        ProcessResult waitForExit() noexcept
        {
            return process_.waitForExit(processTimeout());
        }

        /// Stops the server through its function "shutdown" and returns the peer's exit code, -1 when it did not exit.
        int stop()
        {
            {
                const ClientHolder client{mpcabi::test::connectClient(endpoint_)};
                invoke<void>(*client, "shutdown");
            }
            const ProcessResult result = waitForExit();
            return result.exited ? result.exitCode : -1;
        }

      private:
        std::string endpoint_;
        mpcabi::test::ChildProcess process_;
    };
} // namespace

TEST(TransportMultiprocess, ListenerSurvivesAKilledClaimant)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tmpclaim");
    const LeftoverCleanup cleanup{endpoint};
    ServerPeer server{endpoint};
    expectExit(runPeer({"client-claim-all-and-die", endpoint}), mpcabi::test::ClaimantDiedExitCode,
               "the peer that claimed every listener slot");
    // The accept thread reclaims the dead claimant's slots once per liveness period; the client retries for 3 s.
    expectExit(runPeer({"client-basic", endpoint}), 0, "the client after the claimant died");
    EXPECT_EQ(server.stop(), 0);
}

TEST(TransportMultiprocess, ServerReapsAClientKilledMidCall)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tmpreap");
    const LeftoverCleanup cleanup{endpoint};
    ServerPeer server{endpoint};
    expectExit(runPeer({"client-call-and-die", endpoint}), mpcabi::test::CallerDiedExitCode,
               "the client killed mid-call");
    {
        const ClientHolder client{mpcabi::test::connectClient(endpoint)};
        // What remains is this connection and the server thread of its own calls.
        mpcabi::test::PeerServerStats stats{};
        const auto reaped = [&client, &stats]
        {
            stats = invoke<mpcabi::test::PeerServerStats>(*client, "stats");
            return (stats.connections == 1U) && (stats.responderThreads == 1U);
        };
        if (!mpcabi::test::waitUntil(reaped, std::chrono::seconds{3}))
        {
            throw std::runtime_error{"the server still counts " + std::to_string(stats.connections) +
                                     " connections and " + std::to_string(stats.responderThreads) + " server threads"};
        }
    }
    EXPECT_EQ(server.stop(), 0);
}

TEST(TransportMultiprocess, BlockedCallFailsWhenTheServerIsKilledAndNotReaped)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tmpkill");
    const LeftoverCleanup cleanup{endpoint};
    ServerPeer server{endpoint};
    rd::ConnectSettings settings{};
    settings.livenessPeriod = LivenessPeriod;
    const ClientHolder client{mpcabi::test::connectClient(endpoint, settings)};
    std::atomic<bool> calling{false};
    std::atomic<Clock::rep> failedAt{0};
    mpcabi::test::Thrown thrown{mpcabi::test::ThrewNothing, -1, std::string{}};
    Clock::time_point killedAt{};
    {
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [&client, &calling, &failedAt, &thrown]
            {
                // The first call creates the thread's link, so the next one reaches the server at once.
                static_cast<void>(invoke<int>(*client, "add", 1, 2));
                calling.store(true);
                thrown = mpcabi::test::thrownBy([&client] { invoke<void>(*client, "sleepMs", 10000); });
                failedAt.store(Clock::now().time_since_epoch().count());
            });
        mpcabi::test::expectWithin([&calling] { return calling.load(); }, Patience, "the calling thread's link");
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
        killedAt = Clock::now();
        server.kill();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    mpcabi::test::expectFailure(thrown, mpcabi::test::ThrewTransportError, LastErrorCode::Closed, {},
                                "the call blocked in the killed server");
    // Linux probes the server's token once per liveness period; Windows sees its mutex abandoned at once.
#if defined(_WIN32)
    const Clock::duration bound = LivenessPeriod;
#else
    const Clock::duration bound = (2 * LivenessPeriod) + LivenessPeriod;
#endif
    expectFaster(Clock::time_point{Clock::duration{failedAt.load()}} - killedAt, bound,
                 "the failure of the call after the kill");
    EXPECT_TRUE(server.waitForExit().exited);
}

TEST(TransportMultiprocess, CloseAfterTheServerDiedJoinsIdleCallbackThreads)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tmpidle");
    const LeftoverCleanup cleanup{endpoint};
    ServerPeer server{endpoint};
    const auto handler = std::make_shared<mpcabi::test::TestClientHandler>();
    handler->bind("callback", [](rd::IncomingRequest&, mpcabi::rpc::CallReader& in, mpcabi::rpc::CallWriter& out)
                  { out.write(in.read<int>() + 1); });
    rd::ConnectSettings settings{};
    settings.livenessPeriod = LivenessPeriod;
    ClientHolder client{mpcabi::test::connectClient(endpoint, settings, handler)};
    rd::setCallbacksReady(*client);
    invoke<void>(*client, "fireCallbackFromAServerThread");
    // The server thread keeps its callback link, so the callback thread that served it stays, idle.
    mpcabi::test::expectWithin(
        [&client, &handler]
        { return (handler->dispatches.load() == 1) && (rd::clientStats(*client).responderThreads == 1U); }, Patience,
        "the callback thread serving the server thread");
    server.kill();
    const Clock::time_point start = Clock::now();
    client.close();
    expectFaster(Clock::now() - start, 2 * LivenessPeriod, "close() after the server died");
    EXPECT_EQ(rd::clientStats(*client).responderThreads, 0U);
    EXPECT_TRUE(server.waitForExit().exited);
}

TEST(TransportMultiprocess, NewServerTakesOverAfterTheOwnerWasKilled)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tmptakeover");
    const LeftoverCleanup cleanup{endpoint};
    ServerPeer first{endpoint};
    expectExit(runPeer({"client-basic", endpoint}), 0, "the client of the first server");
    first.kill();
    EXPECT_TRUE(first.waitForExit().exited);
#if !defined(_WIN32)
    // The listener of the dead server keeps its name, so the next server takes it over.
    EXPECT_EQ(mpcabi::test::countSharedMemoryObjectsWithPrefix(endpoint + ".l"), 1U);
#endif
    ServerPeer second{endpoint};
    // Until then a client may claim a slot of the dead server's listener, which the takeover revokes.
    waitUntilListening(endpoint);
    expectExit(runPeer({"client-basic", endpoint}), 0, "the client of the second server");
    EXPECT_EQ(second.stop(), 0);
}

TEST(TransportMultiprocess, ForkChildCannotUseTheParentsConnection)
{
#if defined(_WIN32)
    std::cout << "Windows has no fork; the test does not apply\n";
#else
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tmpfork");
    const LeftoverCleanup cleanup{endpoint};
    ServerPeer server{endpoint};
    // The peer checks its child's failing call and inert token, then its own next call on the same server thread.
    expectExit(runPeer({"client-fork", endpoint}), 0, "the client that forked");
    EXPECT_EQ(server.stop(), 0);
#endif
}

TEST(TransportMultiprocess, ThreadWhoseHookForksEndsInTheChild)
{
#if defined(_WIN32)
    std::cout << "Windows has no fork; the test does not apply\n";
#else
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tmphookfork");
    const LeftoverCleanup cleanup{endpoint};
    expectExit(runPeer({"hook-fork", endpoint}), 0, "the peer whose hooks fork");
#endif
}

TEST(TransportMultiprocess, ServerFunctionCanStopTheServer)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("tmpstop");
    const LeftoverCleanup cleanup{endpoint};
    ServerPeer server{endpoint};
    {
        const ClientHolder client{mpcabi::test::connectClient(endpoint)};
        // The function calls requestServerStop(); its reply still comes.
        mpcabi::test::expectNothingThrown(mpcabi::test::thrownBy([&client] { invoke<void>(*client, "shutdown"); }),
                                          "the call of shutdown");
    }
    // The server's run() returned.
    expectExit(server.waitForExit(), 0, "the server");
}

TEST(TransportMultiprocess, ThreadLocalOwnersCloseAndRelease)
{
    // On Windows those destructors hold the loader lock, which a thread needs to end: the peer hangs, and the
    // test fails, if the close or the release waits for that.
    expectExit(runPeer({"thread-local-owners"}), 0, "the peer whose thread_locals own a connection and a server");
}

int mpcabi::test::prepare(int argc, char** argv)
{
    if (argc != 2)
    {
        return EXIT_FAILURE;
    }
    gPeer = argv[1];
    return RunTests;
}
