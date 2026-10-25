// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Across modules: with mpcabi shared, a handler, trampolines and stubs compiled into the plugin share the
// dispatch state and the last error of the executable's threads.

#include "plugin.hpp"
#include "support/process.hpp"
#include "support/shared_memory_cleanup.hpp"
#include "support/test_main.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <gtest/gtest.h>
#include <mpcabi/c_api.h>
#include <mpcabi/os/liveness.hpp>
#include <mpcabi/rpc.hpp>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
    namespace plugin = mpcabi::test::plugin;
    namespace rpc = mpcabi::rpc;

    std::string gPeerExecutable{};

    std::string uniqueEndpoint(const char* const prefix)
    {
        return std::string{prefix} + "_" + std::to_string(mpcabi::os::currentProcessIdentity().processId) + "_" +
               std::to_string(
                   static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
                   1000000000ULL);
    }

    /// The peer server on `endpoint`, which exits once its client disconnected. Unless exitedCleanly() saw it exit,
    /// the destructor terminates it and removes the shared objects of the endpoint, which it can no longer remove.
    class Peer final
    {
      public:
        explicit Peer(std::string endpoint)
            : endpoint_{std::move(endpoint)}, process_{gPeerExecutable, std::vector<std::string>{endpoint_}}
        {
        }

        ~Peer() noexcept
        {
            if (!exited_)
            {
                process_.terminate();
                mpcabi::test::unlinkSharedMemoryObjectsWithPrefix(endpoint_);
            }
        }

        Peer(const Peer&) = delete;
        Peer& operator=(const Peer&) = delete;

        /// Whether the peer exited with code 0 within 20 s, well below the TIMEOUT of the ctest entry.
        bool exitedCleanly() noexcept
        {
            const mpcabi::test::ProcessResult result = process_.waitForExit(std::chrono::seconds{20});
            exited_ = result.exited;
            return result.exited && (result.exitCode == EXIT_SUCCESS);
        }

      private:
        std::string endpoint_;
        mpcabi::test::ChildProcess process_;
        bool exited_ = false;
    };
} // namespace

TEST(SharedLibrary, PluginHandlerCallRunsOnTheOuterServerThread)
{
    const std::string endpoint = uniqueEndpoint("mpcabi_d7_nested");
    Peer peer{endpoint};
    {
        std::uint64_t nestedThread = 0U;
        rpc::Client client = rpc::connect(endpoint.c_str());
        const plugin::Nested nested = plugin::registerNestedHandler(client, &nestedThread);
        const std::uint64_t outerThread = client.get<std::uint64_t (*)(plugin::Nested)>("outer")(nested);
        EXPECT_TRUE(nestedThread != 0U);
        EXPECT_EQ(nestedThread, outerThread);
    }
    EXPECT_TRUE(peer.exitedCleanly());
}

TEST(SharedLibrary, PluginTrampolineFailureReachesTheCLastError)
{
    const std::string endpoint = uniqueEndpoint("mpcabi_d7_missing");
    Peer peer{endpoint};
    {
        rpc::Client client = rpc::connect(endpoint.c_str());
        mpcabi_last_error_clear();
        EXPECT_EQ(plugin::callMissingFunction(client), 0);
        EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_invalid_name);
        EXPECT_TRUE(std::strstr(mpcabi_last_error_message(), "missing") != nullptr);
    }
    EXPECT_TRUE(peer.exitedCleanly());
}

TEST(SharedLibrary, PluginStubWithAThrowingHandlerReportsRemote)
{
    const std::string endpoint = uniqueEndpoint("mpcabi_d7_remote");
    rpc::ServerOptions options{};
    options.callbackStubs = plugin::callbackStubs();
    const rpc::Server server{endpoint.c_str(), rpc::FunctionCollection{}, options};
    rpc::Client client = rpc::connect(endpoint.c_str());
    const plugin::Callback callback = client.registerCallback<plugin::Callback>(
        "plugin.Callback", [](rpc::CallbackCall&, int) -> int { throw std::runtime_error{"the handler failed"}; });
    mpcabi_last_error_clear();
    EXPECT_EQ(plugin::fire(callback, 1), -1);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_remote_error);
    EXPECT_TRUE(std::strstr(mpcabi_last_error_message(), "the handler failed") != nullptr);
}

TEST(SharedLibrary, PluginStubSetFiresOnlyTheOwnersCallback)
{
    const std::string endpoint = uniqueEndpoint("mpcabi_d7_owners");
    rpc::ServerOptions options{};
    options.callbackStubs = plugin::callbackStubs();
    const rpc::Server server{endpoint.c_str(), rpc::FunctionCollection{}, options};
    // Each sum shows the values that its handler saw, and so whether it ran for the other stub.
    std::atomic<int> firstSum{0};
    std::atomic<int> secondSum{0};
    rpc::Client first = rpc::connect(endpoint.c_str());
    rpc::Client second = rpc::connect(endpoint.c_str());
    const plugin::Callback firstCallback =
        first.registerCallback<plugin::Callback>("plugin.Callback",
                                                 [&firstSum](rpc::CallbackCall&, const int value)
                                                 {
                                                     firstSum += value;
                                                     return value + 1;
                                                 });
    const plugin::Callback secondCallback =
        second.registerCallback<plugin::Callback>("plugin.Callback",
                                                  [&secondSum](rpc::CallbackCall&, const int value)
                                                  {
                                                      secondSum += value;
                                                      return value + 2;
                                                  });
    EXPECT_EQ(plugin::fire(firstCallback, 10), 11);
    EXPECT_EQ(plugin::fire(secondCallback, 20), 22);
    EXPECT_EQ(firstSum.load(), 10);
    EXPECT_EQ(secondSum.load(), 20);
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
