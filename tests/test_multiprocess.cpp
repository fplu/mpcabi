#include "support/heap_fault_backend.hpp"
#include "support/process.hpp"
#include "support/shared_memory_cleanup.hpp"
#include "support/test_main.hpp"
#include "support/transport_harness.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <gtest/gtest.h>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/rpc.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace
{
    std::string gPeerExecutable{};

    /// Per child, well below the TIMEOUT of the ctest entry, so the harness reports a hang and cleans up.
    std::chrono::milliseconds processTimeout() noexcept
    {
        return std::chrono::milliseconds{20000};
    }

    std::string endpointName(const char* const suffix)
    {
        return std::string{"mpcabi_mp_"} + suffix + "_" +
               std::to_string(
                   static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
                   1000000000ULL);
    }

    void requireSuccessfulExit(mpcabi::test::ChildProcess& process, const char* const label)
    {
        const mpcabi::test::ProcessResult result = process.waitForExit(processTimeout());
        if (!result.exited)
        {
            throw std::runtime_error{std::string{label} + " timed out"};
        }
        if (result.exitCode != EXIT_SUCCESS)
        {
            throw std::runtime_error{std::string{label} + " failed with exit code " + std::to_string(result.exitCode)};
        }
    }

    /// A peer server; its clients connect at once, as connect waits for the server. Unless the test saw it exit, the
    /// destructor stops it through a stop client, or else terminates it and removes the shared objects of the
    /// endpoint, which it can no longer remove itself.
    class PeerServerProcessGuard final
    {
      public:
        PeerServerProcessGuard(const std::string_view endpoint, const std::string_view startCommand,
                               const std::string_view stopCommand, const std::string_view label)
            : endpoint_{endpoint}, stopCommand_{stopCommand}, label_{label},
              process_{gPeerExecutable, std::vector<std::string>{std::string{startCommand}, endpoint_}}, stopped_{false}
        {
        }

        ~PeerServerProcessGuard() noexcept
        {
            if ((!stopped_) && (!stopThroughAClient()))
            {
                process_.terminate();
                mpcabi::test::unlinkSharedMemoryObjectsWithPrefix(endpoint_);
            }
        }

        PeerServerProcessGuard(const PeerServerProcessGuard&) = delete;
        PeerServerProcessGuard& operator=(const PeerServerProcessGuard&) = delete;

        void stop()
        {
            mpcabi::test::ChildProcess stopClient{gPeerExecutable, std::vector<std::string>{stopCommand_, endpoint_}};
            requireSuccessfulExit(stopClient, (std::string{label_} + " stop client").c_str());
            waitStopped();
        }

        void waitStopped()
        {
            requireSuccessfulExit(process_, label_.c_str());
            stopped_ = true;
        }

        /// Waits for the server to exit with `exitCode`, as after a crash, and removes the shared objects of the
        /// endpoint, which it can no longer remove itself.
        void waitCrashed(const int exitCode)
        {
            const mpcabi::test::ProcessResult result = process_.waitForExit(processTimeout());
            if ((!result.exited) || (result.exitCode != exitCode))
            {
                throw std::runtime_error{label_ + " did not exit with code " + std::to_string(exitCode)};
            }
            stopped_ = true;
            mpcabi::test::unlinkSharedMemoryObjectsWithPrefix(endpoint_);
        }

      private:
        /// Whether the server exited once a stop client asked it to.
        bool stopThroughAClient() noexcept
        {
            try
            {
                mpcabi::test::ChildProcess stopClient{gPeerExecutable,
                                                      std::vector<std::string>{stopCommand_, endpoint_}};
                static_cast<void>(stopClient.waitForExit(processTimeout()));
                return process_.waitForExit(processTimeout()).exited;
            }
            catch (...)
            {
                return false;
            }
        }

        std::string endpoint_;
        std::string stopCommand_;
        std::string label_;
        mpcabi::test::ChildProcess process_;
        bool stopped_;
    };

    namespace rpc = mpcabi::rpc;

    int addOne(const int value)
    {
        return value + 1;
    }

    /// What the hooks of a Server in this process saw.
    struct ConnectionLog final
    {
        std::atomic<rpc::ConnectionId> connected{rpc::NoConnection};
        std::atomic<rpc::ConnectionId> disconnected{rpc::NoConnection};
        std::atomic<int> disconnects{0};
    };

    /// A Server of addOne() in this process whose hooks fill `hooks`.
    struct LoggingServer final
    {
        explicit LoggingServer(const char* const suffix)
            : endpoint{endpointName(suffix)}, hooks{}, server{endpoint.c_str(), functions(), options(hooks)}
        {
        }

        bool awaitDisconnect() const
        {
            return mpcabi::test::waitUntil([this] { return hooks.disconnects.load() == 1; }, processTimeout());
        }

        static rpc::FunctionCollection functions()
        {
            rpc::FunctionCollection result;
            result.bind("addOne", &addOne);
            return result;
        }

        static rpc::ServerOptions options(ConnectionLog& target)
        {
            rpc::ServerOptions result{};
            // Linux finds a dead client within one liveness period.
            result.livenessPeriod = std::chrono::milliseconds{100};
            result.onConnect = [&target](const rpc::ConnectionId connection) { target.connected.store(connection); };
            result.onDisconnect =
                [&target](const rpc::ConnectionId connection, const rpc::ReleasedCallback*, std::size_t)
            {
                target.disconnected.store(connection);
                target.disconnects.fetch_add(1);
            };
            return result;
        }

        std::string endpoint;
        ConnectionLog hooks;
        rpc::Server server;
    };

    /// The callback type of mode client-heap-growth of the peer.
    using OnGrown = int (*)(const int*);

    /// The heap that fillGrown() allocates from; this process owns it.
    mpcabi::heap::ServerHeap* gGrownHeap = nullptr;

    /// Adds a segment to gGrownHeap and passes the client's callback a pointer into it that holds `value`.
    int fillGrown(const OnGrown callback, const int value)
    {
        // The largest block fills an empty segment, so the second one needs a segment of its own.
        const std::size_t bytes = gGrownHeap->heap().maxAllocationBytes();
        void* const first = gGrownHeap->malloc(bytes);
        void* const second = gGrownHeap->malloc(bytes);
        int result = -1;
        if ((first != nullptr) && (second != nullptr))
        {
            int* const grown = static_cast<int*>(second);
            *grown = value;
            result = callback(grown);
        }
        gGrownHeap->free(first);
        gGrownHeap->free(second);
        return result;
    }
} // namespace

TEST(MultiprocessRpc, CallsAcrossProcesses)
{
    const std::string endpoint = endpointName("basic");
    PeerServerProcessGuard server{endpoint, "server", "client-stop", "server"};
    mpcabi::test::ChildProcess client{gPeerExecutable, {"client-basic", endpoint}};
    requireSuccessfulExit(client, "basic client");
    server.stop();
}

TEST(MultiprocessRpc, RunsNestedCallbackAndRemoteCallAcrossProcesses)
{
    const std::string endpoint = endpointName("nested");
    PeerServerProcessGuard server{endpoint, "server", "client-stop", "server"};
    mpcabi::test::ChildProcess client{gPeerExecutable, {"client-nested", endpoint}};
    requireSuccessfulExit(client, "nested client");
    server.stop();
}

TEST(MultiprocessRpc, AcceptsConcurrentClientsAcrossProcesses)
{
    const std::string endpoint = endpointName("multi_client");
    PeerServerProcessGuard server{endpoint, "server", "client-stop", "server"};
    mpcabi::test::ChildProcess client0{gPeerExecutable, {"client-basic", endpoint}};
    mpcabi::test::ChildProcess client1{gPeerExecutable, {"client-nested", endpoint}};
    requireSuccessfulExit(client0, "basic client");
    requireSuccessfulExit(client1, "nested client");
    server.stop();
}

TEST(MultiprocessRpc, CleansServerOwnedTransportObjectsAfterStop)
{
    const std::string endpoint = endpointName("cleanup");
    {
        PeerServerProcessGuard server{endpoint, "server", "client-stop", "server"};
        mpcabi::test::ChildProcess client{gPeerExecutable, {"client-basic", endpoint}};
        requireSuccessfulExit(client, "cleanup client");
        server.stop();
    }
    EXPECT_EQ(mpcabi::test::countSharedMemoryObjectsWithPrefix(endpoint), 0U);
}

TEST(MultiprocessRpc, SurvivesUncleanClientExitAndAcceptsNextClient)
{
    const std::string endpoint = endpointName("unclean_exit");
    PeerServerProcessGuard server{endpoint, "server", "client-stop", "server"};
    mpcabi::test::ChildProcess crashingClient{gPeerExecutable, {"client-crash-after-connect", endpoint}};
    const mpcabi::test::ProcessResult crashResult = crashingClient.waitForExit(processTimeout());
    EXPECT_TRUE(crashResult.exited);
    // 66: the client connected before it died.
    EXPECT_EQ(crashResult.exitCode, 66);
    mpcabi::test::ChildProcess healthyClient{gPeerExecutable, {"client-basic", endpoint}};
    requireSuccessfulExit(healthyClient, "healthy client after unclean exit");
    server.stop();
}

TEST(MultiprocessRpc, ReapsSequentialCleanClientSessionsWithDynamicStorage)
{
    const std::string endpoint = endpointName("sequential_reap");
    PeerServerProcessGuard server{endpoint, "server", "client-stop", "server"};
    // With the server and the stop client, 8 processes.
    for (int index = 0; index < 6; ++index)
    {
        mpcabi::test::ChildProcess client{gPeerExecutable, {"client-basic", endpoint}};
        requireSuccessfulExit(client, "sequential reap client");
    }
    server.stop();
}

TEST(MultiprocessRpc, HandlesConcurrentConnectDisconnectStress)
{
    const std::string endpoint = endpointName("churn");
    PeerServerProcessGuard server{endpoint, "server", "client-stop", "server"};
    // With the server and the stop client, 8 processes.
    for (int wave = 0; wave < 2; ++wave)
    {
        std::vector<mpcabi::test::ChildProcess> clients{};
        clients.reserve(3U);
        for (int index = 0; index < 3; ++index)
        {
            clients.emplace_back(gPeerExecutable, std::vector<std::string>{"client-basic", endpoint});
        }
        for (std::size_t index = 0U; index < clients.size(); ++index)
        {
            requireSuccessfulExit(clients[index], "churn client");
        }
    }
    server.stop();
}

TEST(MultiprocessRpc, CopyCStringGivesTheHandlerACopyOfEachString)
{
    const std::string endpoint = endpointName("copy_cstring");
    PeerServerProcessGuard server{endpoint, "copy-cstring-server", "client-stop", "copy-cstring server"};
    mpcabi::test::ChildProcess client{gPeerExecutable, {"client-copy-cstring", endpoint}};
    requireSuccessfulExit(client, "copy-cstring client");
    server.waitStopped();
}

TEST(MultiprocessRpc, OnDisconnectFollowsAClientThatDied)
{
    const LoggingServer server{"died"};
    mpcabi::test::ChildProcess client{gPeerExecutable, {"client-call-and-die", server.endpoint}};
    const mpcabi::test::ProcessResult result = client.waitForExit(processTimeout());
    EXPECT_TRUE(result.exited);
    EXPECT_EQ(result.exitCode, 67);
    // The server finds the client dead and closes the connection it saw open.
    EXPECT_TRUE(server.awaitDisconnect());
    EXPECT_TRUE(server.hooks.connected.load() != rpc::NoConnection);
    EXPECT_EQ(server.hooks.disconnected.load(), server.hooks.connected.load());
}

TEST(MultiprocessRpc, StandInReportsAServerThatDiedDuringTheCall)
{
    const std::string endpoint = endpointName("died");
    PeerServerProcessGuard server{endpoint, "server", "client-stop", "server"};
    rpc::Client client = rpc::connect(endpoint.c_str());
    const auto crash =
        client.get<int (*)(int) noexcept>("crashServer", [](const int value) noexcept { return -value; });
    EXPECT_EQ(crash(5), -5);
    EXPECT_TRUE(mpcabi::lastErrorCode() == mpcabi::LastErrorCode::Closed);
    client.close();
    // 37: crashServer() ends the server process during the call.
    server.waitCrashed(37);
    mpcabi::clearLastError();
}

TEST(MultiprocessRpc, TimeoutOfACallRacesWithTheDeathOfTheServer)
{
    const std::string endpoint = endpointName("timeout_died");
    PeerServerProcessGuard server{endpoint, "server", "client-stop", "server"};
    rpc::ConnectOptions options{};
    // Linux then sees the death only after the timeout, which closes the connection while the watcher sleeps.
    options.livenessPeriod = std::chrono::hours{1};
    rpc::Client client = rpc::connect(endpoint.c_str(), options);
    const auto crash = client.get<int (*)(int)>("crashServer", std::chrono::milliseconds{500});
    const mpcabi::test::Thrown thrown = mpcabi::test::thrownBy([crash] { static_cast<void>(crash(5)); });
    EXPECT_EQ(thrown.kind, mpcabi::test::ThrewTransportError);
#if defined(_WIN32)
    // Windows sees the death at once.
    EXPECT_TRUE((thrown.code == static_cast<int>(mpcabi::LastErrorCode::Closed)) ||
                (thrown.code == static_cast<int>(mpcabi::LastErrorCode::Timeout)));
#else
    EXPECT_EQ(thrown.code, static_cast<int>(mpcabi::LastErrorCode::Timeout));
#endif
    EXPECT_FALSE(client.isOpen());
    client.close();
    server.waitCrashed(37);
    mpcabi::clearLastError();
}

TEST(MultiprocessRpc, NamespaceScopeClientLetsMainReturn)
{
    const LoggingServer server{"namespace_client"};
    mpcabi::test::ChildProcess client{gPeerExecutable, {"client-namespace-scope", server.endpoint}};
    requireSuccessfulExit(client, "namespace-scope client");
    EXPECT_TRUE(server.awaitDisconnect());
}

TEST(MultiprocessRpc, ResolveAcceptsASegmentAddedAfterTheClientOpenedTheHeap)
{
    if (mpcabi::test::skipWithoutFaultBackend("MultiprocessRpc.ResolveAcceptsASegmentAddedAfterTheClientOpenedTheHeap"))
    {
        return;
    }
    const std::string endpoint = endpointName("grown");
    // Created before the Server, so a client that connected finds it.
    mpcabi::heap::ServerHeap heap{endpoint + ".grown", 65536U, 16384U, 4U};
    gGrownHeap = &heap;
    rpc::FunctionCollection functions;
    functions.bind("fillGrown", &fillGrown);
    rpc::ServerOptions options{};
    options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnGrown, 1U>{"OnGrown"}};
    {
        const rpc::Server server{endpoint.c_str(), functions, options};
        mpcabi::test::ChildProcess client{gPeerExecutable, {"client-heap-growth", endpoint}};
        requireSuccessfulExit(client, "heap growth client");
    }
    gGrownHeap = nullptr;
    EXPECT_TRUE(heap.heap().segmentCount() >= 2U);
}

TEST(MultiprocessSharedHeap, ExchangesRawPointersAllocatedByBothProcesses)
{
    if (mpcabi::test::skipWithoutFaultBackend("MultiprocessSharedHeap.ExchangesRawPointersAllocatedByBothProcesses"))
    {
        return;
    }
    const std::string endpoint = endpointName("pointer_exchange");
    PeerServerProcessGuard server{endpoint, "pointer-exchange-server", "client-stop", "pointer exchange server"};
    mpcabi::test::ChildProcess client{gPeerExecutable, {"client-pointer-exchange", endpoint}};
    requireSuccessfulExit(client, "pointer exchange client");
    server.waitStopped();
}

int mpcabi::test::prepare(int argc, char** argv)
{
    if (argc != 2)
    {
        return EXIT_FAILURE;
    }
    gPeerExecutable = argv[1];
    return RunTests;
}
