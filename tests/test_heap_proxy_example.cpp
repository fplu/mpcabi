// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The heap_proxy example: its scenario, and what its peers do with an owner that is gone, a forged string, a segment
// added after the proxy opened the heap, and SIGTERM.

#include "common.h"
#include "ipc_traits.hpp"
#include "support/heap_addresses.hpp"
#include "support/heap_fault_backend.hpp"
#include "support/process.hpp"
#include "support/shared_memory_cleanup.hpp"
#include "support/test_main.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <initializer_list>
#include <iterator>
#include <mpcabi/heap.hpp>
#include <mpcabi/rpc.hpp>
#include <stdexcept>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <csignal>
#endif

namespace
{
    namespace rpc = mpcabi::rpc;

    std::string gPeerExecutable{};
    std::string gExpectedOutput{};

    /// Per child, well below the TIMEOUT of the ctest entry, so the harness reports a hang and cleans up.
    constexpr std::chrono::seconds ChildTimeout{20};

    void require(const bool condition, const std::string& message)
    {
        if (!condition)
        {
            throw std::runtime_error{message};
        }
    }

    /// The prefix of the heap and endpoints of one test, as the peers derive them.
    std::string uniqueName(const char* const suffix)
    {
        return std::string{"mpcabi_heap_proxy_"} + suffix + "_" +
               std::to_string(
                   static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
                   1000000000ULL);
    }

    /// The text of the file at `path`, with each CRLF as LF: Windows writes CRLF to redirected output.
    std::string readText(const std::string& path)
    {
        std::ifstream file{path, std::ios::binary};
        const std::string text{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
        std::string result;
        for (std::size_t index = 0U; index < text.size(); ++index)
        {
            if ((text[index] != '\r') || (index + 1U == text.size()) || (text[index + 1U] != '\n'))
            {
                result.push_back(text[index]);
            }
        }
        return result;
    }

    /// The file that receives what peer `role` of `prefix` prints, standard error included.
    std::string outputPath(const std::string& prefix, const char* const role)
    {
        return (std::filesystem::temp_directory_path() / (prefix + "." + role + ".txt")).string();
    }

    void requireSuccessfulExit(mpcabi::test::ChildProcess& process, const std::string& label)
    {
        const mpcabi::test::ProcessResult result = process.waitForExit(ChildTimeout);
        require(result.exited, label + " timed out");
        require(result.exitCode == EXIT_SUCCESS, label + " failed with exit code " + std::to_string(result.exitCode));
    }

    /// A server peer, owner or proxy, with the names of `prefix`, which prints to outputPath(). Unless
    /// waitSuccessful() saw it exit, the destructor terminates it and removes the shared objects of the prefix, which
    /// it can no longer remove itself.
    class ServerPeer final
    {
      public:
        ServerPeer(const char* const role, const std::string& prefix)
            : role_{role}, prefix_{prefix},
              process_{gPeerExecutable, std::vector<std::string>{role, prefix}, outputPath(prefix, role),
                       mpcabi::test::CapturedStreams::OutputAndErrors},
              stopped_{false}
        {
        }

        ~ServerPeer() noexcept
        {
            if (!stopped_)
            {
                process_.terminate();
                mpcabi::test::unlinkSharedMemoryObjectsWithPrefix(prefix_);
            }
        }

        ServerPeer(const ServerPeer&) = delete;
        ServerPeer& operator=(const ServerPeer&) = delete;

        mpcabi::test::ChildProcess& process() noexcept
        {
            return process_;
        }

        void waitSuccessful()
        {
            requireSuccessfulExit(process_, "the " + role_);
            stopped_ = true;
        }

      private:
        std::string role_;
        std::string prefix_;
        mpcabi::test::ChildProcess process_;
        bool stopped_;
    };

    /// Connects to the proxy of `prefix`, which serves once it opened the owner's heap. A proxy that cannot open it
    /// gives up after 10 s, the handshake timeout too, and this then waits for it to exit, so that it printed why.
    rpc::Client connectToProxy(ServerPeer& proxy, const std::string& prefix)
    {
        try
        {
            return rpc::connect((prefix + ".proxy").c_str());
        }
        catch (const rpc::RpcError&)
        {
            static_cast<void>(proxy.process().waitForExit(ChildTimeout));
            throw;
        }
    }

    /// Runs `scenario` with the prefix of a new owner, up to three times while the proxy, the client or this process
    /// could not reserve the heap's window. The owner lets the operating system choose the heap's base, where an
    /// opener can hold a mapping of its own (docs/troubleshooting.md#heap-window-in-use); another owner gets another
    /// base. Any other failure fails the test with what the peers printed.
    template <typename Scenario>
    void runScenario(const char* const suffix, const Scenario& scenario)
    {
        constexpr int attempts = 3;
        for (int attempt = 1;; ++attempt)
        {
            const std::string prefix = uniqueName(suffix);
            bool failed = true;
            bool conflict = false;
            std::string failure{};
            try
            {
                scenario(prefix);
                failed = false;
            }
            catch (const mpcabi::heap::HeapError& error)
            {
                conflict = mpcabi::test::isWindowConflict(error);
                failure = error.what();
            }
            catch (const std::exception& error)
            {
                failure = error.what();
            }
            // The scenario's peers have exited or were terminated.
            for (const char* const role : {"owner", "proxy", "client"})
            {
                const std::string path = outputPath(prefix, role);
                const std::string printed = readText(path);
                static_cast<void>(std::remove(path.c_str()));
                conflict = conflict || (printed.find("shared heap window at ") != std::string::npos);
                if (!printed.empty())
                {
                    failure += std::string{"\nthe "} + role + " printed:\n" + printed;
                }
            }
            if (!failed)
            {
                return;
            }
            if ((!conflict) || (attempt == attempts))
            {
                throw std::runtime_error{failure};
            }
            std::printf("%s: the heap's window was taken, trying another owner:\n%s\n", prefix.c_str(),
                        failure.c_str());
        }
    }

    /// Has the layout of HeapProxyStackString, but travels with its size as given.
    struct ForgedString final
    {
        const char* data;
        std::size_t size;
    };

    int ignoreLine(rpc::CallbackCall& /*call*/, const char* const /*text*/) noexcept
    {
        return 0;
    }
} // namespace

namespace mpcabi::rpc
{
    template <>
    struct IpcTypeTraits<ForgedString>
    {
        static constexpr TransferKind Kind = TransferKind::Custom;

        struct Adapter final
        {
            static void writeArgument(CallWriter& writer, const ForgedString& value)
            {
                writer.write(writer.pushArray(value.data, std::strlen(value.data) + 1U));
                writer.write(value.size);
            }

            static ForgedString readArgument(CallReader& /*reader*/)
            {
                throw StackError{LastErrorCode::InvalidArgument, "a forged string is never read"};
            }
        };
    };
} // namespace mpcabi::rpc

TEST(HeapProxyExample, ClientPrintsTheResultOfMeasureTexts)
{
    if (mpcabi::test::skipWithoutFaultBackend("HeapProxyExample.ClientPrintsTheResultOfMeasureTexts"))
    {
        return;
    }
    runScenario("scenario",
                [](const std::string& prefix)
                {
                    ServerPeer owner{"owner", prefix};
                    ServerPeer proxy{"proxy", prefix};
                    // The proxy serves once it opened the owner's heap.
                    static_cast<void>(connectToProxy(proxy, prefix));
                    mpcabi::test::ChildProcess client{gPeerExecutable, std::vector<std::string>{"client", prefix},
                                                      outputPath(prefix, "client"),
                                                      mpcabi::test::CapturedStreams::OutputAndErrors};
                    requireSuccessfulExit(client, "the client");
                    require(readText(outputPath(prefix, "client")) == readText(gExpectedOutput),
                            "the client did not print the expected output");
                    proxy.waitSuccessful();
                    owner.waitSuccessful();
                });
}

TEST(HeapProxyExample, ProxyReturnsAnErrorCodeOnceTheOwnerIsGone)
{
    if (mpcabi::test::skipWithoutFaultBackend("HeapProxyExample.ProxyReturnsAnErrorCodeOnceTheOwnerIsGone"))
    {
        return;
    }
    runScenario("gone",
                [](const std::string& prefix)
                {
                    ServerPeer owner{"owner", prefix};
                    ServerPeer proxy{"proxy", prefix};
                    // The proxy serves once it opened the owner's heap.
                    rpc::Client client = connectToProxy(proxy, prefix);
                    mpcabi::heap::ClientHeap heap{prefix.c_str()};
                    char* const text = static_cast<char*>(heap.malloc(8U));
                    require(text != nullptr, "malloc failed");
                    std::memcpy(text, "shared", 7U);
                    {
                        rpc::Client toOwner = rpc::connect((prefix + ".owner").c_str());
                        require(toOwner.get<HeapProxyStop>("stop")() == 0, "the owner did not stop");
                    }
                    owner.waitSuccessful();
                    const rpc::CallbackGuard<HeapProxyPrintLine> printLine =
                        client.registerCallbackWithGuard<HeapProxyPrintLine>("HeapProxyPrintLine", &ignoreLine);
                    const int result = client.get<HeapProxyMeasureTexts>("measure_texts")(
                        HeapProxyStackString{"stack", 5U}, text, printLine.get());
                    require(result == HEAP_PROXY_OWNER_FAILED, "measure_texts returned " + std::to_string(result));
                    heap.free(text);
                    require(client.get<HeapProxyStop>("stop")() == 0, "the proxy did not stop");
                    proxy.waitSuccessful();
                });
}

TEST(HeapProxyExample, OwnerRefusesASizeAboveThePushedBytes)
{
    if (mpcabi::test::skipWithoutFaultBackend("HeapProxyExample.OwnerRefusesASizeAboveThePushedBytes"))
    {
        return;
    }
    runScenario(
        "forged",
        [](const std::string& prefix)
        {
            ServerPeer owner{"owner", prefix};
            rpc::Client client = rpc::connect((prefix + ".owner").c_str());
            bool refused = false;
            try
            {
                static_cast<void>(client.get<char* (*)(ForgedString)>("allocate_text")(ForgedString{"abc", 10U}));
            }
            catch (const rpc::RpcError& error)
            {
                refused = std::string{error.what()}.find("the size of a stack string differs from its bytes") !=
                          std::string::npos;
            }
            require(refused, "the owner accepted a size above the pushed bytes");
            char* const text = client.get<HeapProxyAllocateText>("allocate_text")(HeapProxyStackString{"abc", 3U});
            require(text != nullptr, "the owner refused a matching size");
            require(client.get<HeapProxyFreeText>("free_text")(text) == 0, "free_text failed");
            require(client.get<HeapProxyStop>("stop")() == 0, "the owner did not stop");
            client.close();
            owner.waitSuccessful();
        });
}

TEST(HeapProxyExample, ProxyAcceptsATextInASegmentAddedAfterItOpenedTheHeap)
{
    if (mpcabi::test::skipWithoutFaultBackend("HeapProxyExample.ProxyAcceptsATextInASegmentAddedAfterItOpenedTheHeap"))
    {
        return;
    }
    // Each text travels on the owner's call stack, which MPCABI_MAX_STACK_BYTES below 64 KiB cannot hold.
    if constexpr (rpc::MaxStackBytes < 65536U)
    {
        std::printf("SKIPPED HeapProxyExample.ProxyAcceptsATextInASegmentAddedAfterItOpenedTheHeap: "
                    "MPCABI_MAX_STACK_BYTES is below 64 KiB\n");
    }
    else
    {
        runScenario("segment",
                    [](const std::string& prefix)
                    {
                        ServerPeer owner{"owner", prefix};
                        ServerPeer proxy{"proxy", prefix};
                        // The proxy serves once it opened the heap, which then has one segment.
                        rpc::Client client = connectToProxy(proxy, prefix);
                        mpcabi::heap::ClientHeap heap{prefix.c_str()};
                        rpc::Client toOwner = rpc::connect((prefix + ".owner").c_str());
                        const auto allocate = toOwner.get<HeapProxyAllocateText>("allocate_text");
                        // Two texts of 40000 bytes do not fit in one segment of 64 KiB: the owner adds segment 1 for
                        // the second.
                        const std::string big(40000U, 'x');
                        char* const first = allocate(HeapProxyStackString{big.c_str(), big.size()});
                        char* const second = allocate(HeapProxyStackString{big.c_str(), big.size()});
                        require((first != nullptr) && (second != nullptr), "allocate_text failed");
                        const std::uintptr_t offset = reinterpret_cast<std::uintptr_t>(second) -
                                                      reinterpret_cast<std::uintptr_t>(heap.heap().fixedBaseAddress());
                        require(offset / heap.heap().segmentBytes() == 1U, "the second text is not in segment 1");
                        const rpc::CallbackGuard<HeapProxyPrintLine> printLine =
                            client.registerCallbackWithGuard<HeapProxyPrintLine>("HeapProxyPrintLine", &ignoreLine);
                        const int result = client.get<HeapProxyMeasureTexts>("measure_texts")(
                            HeapProxyStackString{"stack", 5U}, second, printLine.get());
                        require(result == 40005, "measure_texts returned " + std::to_string(result));
                        const auto freeText = toOwner.get<HeapProxyFreeText>("free_text");
                        require((freeText(first) == 0) && (freeText(second) == 0), "free_text failed");
                        toOwner.close();
                        // Stops the owner too.
                        require(client.get<HeapProxyStop>("stop")() == 0, "the proxy did not stop");
                        proxy.waitSuccessful();
                        owner.waitSuccessful();
                    });
    }
}

#if !defined(_WIN32)
TEST(HeapProxyExample, SigtermStopsTheOwnerAndTheProxy)
{
    if (mpcabi::test::skipWithoutFaultBackend("HeapProxyExample.SigtermStopsTheOwnerAndTheProxy"))
    {
        return;
    }
    runScenario("sigterm",
                [](const std::string& prefix)
                {
                    ServerPeer owner{"owner", prefix};
                    ServerPeer proxy{"proxy", prefix};
                    // The proxy serves once both blocked their signals.
                    static_cast<void>(connectToProxy(proxy, prefix));
                    proxy.process().sendSignal(SIGTERM);
                    owner.process().sendSignal(SIGTERM);
                    proxy.waitSuccessful();
                    owner.waitSuccessful();
                    require(mpcabi::test::countSharedMemoryObjectsWithPrefix(prefix) == 0U,
                            "shared objects of " + prefix + " are left");
                });
}
#endif

int mpcabi::test::prepare(int argc, char** argv)
{
    if (argc != 3)
    {
        std::fprintf(stderr, "usage: mpcabi_heap_proxy_example_tests <peer> <expected output>\n");
        return EXIT_FAILURE;
    }
    gPeerExecutable = argv[1];
    gExpectedOutput = argv[2];
    return RunTests;
}
