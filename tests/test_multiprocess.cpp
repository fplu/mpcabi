#include "support/process.hpp"
#include "support/shared_memory_cleanup.hpp"

#include <chrono>
#include <cstdlib>
#include <gtest/gtest.h>
#include <mpcabi/heap/fault_mapping.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{
    std::string gPeerExecutable{};
    constexpr int FaultBackendUnsupportedExitCode = 77;

#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(undefined_behavior_sanitizer)
#define MPCABI_TEST_SANITIZER_BUILD 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_UNDEFINED__)
#define MPCABI_TEST_SANITIZER_BUILD 1
#endif

    std::chrono::milliseconds processTimeout() noexcept
    {
#if defined(MPCABI_TEST_SANITIZER_BUILD)
        return std::chrono::milliseconds{60000};
#else
        return std::chrono::milliseconds{10000};
#endif
    }

    bool sanitizerBuild() noexcept
    {
#if defined(MPCABI_TEST_SANITIZER_BUILD)
        return true;
#else
        return false;
#endif
    }

    std::string endpointName(const char* const suffix)
    {
        return std::string{"mpcabi_mp_"} + suffix + "_" +
               std::to_string(
                   static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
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

    void requireSuccessfulOrUnsupportedExit(mpcabi::test::ChildProcess& process, const char* const label)
    {
        const mpcabi::test::ProcessResult result = process.waitForExit(processTimeout());
        if (!result.exited)
        {
            throw std::runtime_error{std::string{label} + " timed out"};
        }
        if ((result.exitCode != EXIT_SUCCESS) && (result.exitCode != FaultBackendUnsupportedExitCode))
        {
            throw std::runtime_error{std::string{label} + " failed with exit code " + std::to_string(result.exitCode)};
        }
    }

    void requireFailureOrUnsupportedExit(mpcabi::test::ChildProcess& process, const char* const label)
    {
        const mpcabi::test::ProcessResult result = process.waitForExit(processTimeout());
        if (!result.exited)
        {
            throw std::runtime_error{std::string{label} + " timed out"};
        }
        if (result.exitCode == EXIT_SUCCESS)
        {
            throw std::runtime_error{std::string{label} + " unexpectedly succeeded"};
        }
    }

    class PeerServerProcessGuard final
    {
      public:
        PeerServerProcessGuard(const std::string_view endpoint, const std::string_view startCommand,
                               const std::string_view stopCommand, const std::string_view label)
            : endpoint_{endpoint}, stopCommand_{stopCommand}, label_{label},
              process_{gPeerExecutable, std::vector<std::string>{std::string{startCommand}, endpoint_}}, stopped_{false}
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{200});
        }

        ~PeerServerProcessGuard() noexcept
        {
            if (!stopped_)
            {
                try
                {
                    mpcabi::test::ChildProcess stopClient{
                        gPeerExecutable, std::vector<std::string>{stopCommand_, endpoint_}};
                    static_cast<void>(stopClient.waitForExit(processTimeout()));
                    static_cast<void>(process_.waitForExit(processTimeout()));
                }
                catch (...)
                {
                    process_.terminate();
                }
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

        void terminate() noexcept
        {
            process_.terminate();
            stopped_ = true;
        }

      private:
        std::string endpoint_;
        std::string stopCommand_;
        std::string label_;
        mpcabi::test::ChildProcess process_;
        bool stopped_;
    };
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
    EXPECT_TRUE(crashResult.exitCode != EXIT_SUCCESS);
    mpcabi::test::ChildProcess healthyClient{gPeerExecutable, {"client-basic", endpoint}};
    requireSuccessfulExit(healthyClient, "healthy client after unclean exit");
    server.stop();
}

TEST(MultiprocessRpc, ServerKeepsAcceptingWhenOneSessionMutexOwnerDies)
{
    const std::string endpoint = endpointName("dead_mutex_owner");
    PeerServerProcessGuard server{endpoint, "server", "client-stop", "server"};
    mpcabi::test::ChildProcess deadClient{gPeerExecutable, {"client-die-holding-session-mutex", endpoint}};
    const mpcabi::test::ProcessResult deadResult = deadClient.waitForExit(processTimeout());
    EXPECT_TRUE(deadResult.exited);
    EXPECT_TRUE(deadResult.exitCode != EXIT_SUCCESS);
    mpcabi::test::ChildProcess healthyClient{gPeerExecutable, {"client-basic", endpoint}};
    requireSuccessfulExit(healthyClient, "healthy client after dead mutex owner");
    server.terminate();
    mpcabi::test::unlinkSharedMemoryObjectsWithPrefix(endpoint);
}

TEST(MultiprocessRpc, ReapsSequentialCleanClientSessionsWithDynamicStorage)
{
    const std::string endpoint = endpointName("sequential_reap");
    PeerServerProcessGuard server{endpoint, "server", "client-stop", "server"};
    for (int index = 0; index < 80; ++index)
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
    for (int wave = 0; wave < 4; ++wave)
    {
        std::vector<mpcabi::test::ChildProcess> clients{};
        clients.reserve(24U);
        for (int index = 0; index < 24; ++index)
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

TEST(MultiprocessRpc, MaterializedCallbackCopiesRemoteCStringAndReusesStackStorage)
{
    const std::string endpoint = endpointName("materialized_callback");
    PeerServerProcessGuard server{endpoint, "materialized-callback-server", "client-stop",
                                  "materialized callback server"};
    mpcabi::test::ChildProcess client{gPeerExecutable, {"client-materialized-callback", endpoint}};
    requireSuccessfulExit(client, "materialized callback client");
    server.waitStopped();
}

TEST(MultiprocessSharedHeap, ExchangesRawPointersAllocatedByBothProcesses)
{
    if (!mpcabi::heap::faultMappingBackendAvailable())
    {
        return;
    }
    const std::string endpoint = endpointName("pointer_exchange");
    PeerServerProcessGuard server{endpoint, "pointer-exchange-server", "client-stop",
                                  "pointer exchange server"};
    mpcabi::test::ChildProcess client{gPeerExecutable, {"client-pointer-exchange", endpoint}};
    requireSuccessfulExit(client, "pointer exchange client");
    server.waitStopped();
}

TEST(MultiprocessFaultMapping, MapsCommittedHeapSegmentOnFault)
{
    if (sanitizerBuild())
    {
        return;
    }
    const std::string endpoint = endpointName("fault_positive");
    PeerServerProcessGuard server{endpoint, "fault-server", "fault-stop", "fault server"};
    mpcabi::test::ChildProcess client{gPeerExecutable, {"fault-client", endpoint}};
    requireSuccessfulOrUnsupportedExit(client, "fault client");
    server.stop();
}

TEST(MultiprocessFaultMapping, RejectsFaultOutsideRegisteredHeap)
{
    if (sanitizerBuild())
    {
        return;
    }
    const std::string endpoint = endpointName("fault_negative");
    PeerServerProcessGuard server{endpoint, "fault-server", "fault-stop", "fault server"};
    mpcabi::test::ChildProcess client{gPeerExecutable, {"fault-client-negative", endpoint}};
    requireFailureOrUnsupportedExit(client, "negative fault client");
    server.stop();
}

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        return EXIT_FAILURE;
    }
    gPeerExecutable = argv[1];
    return testing::RunAllTests();
}
