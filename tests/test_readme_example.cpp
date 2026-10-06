#include "support/process.hpp"

#include <chrono>
#include <cstdlib>
#include <gtest/gtest.h>
#include <mpcabi/heap/fault_mapping.hpp>
#include <stdexcept>
#include <string>
#include <thread>

namespace
{
    std::string gPeerExecutable{};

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
        return std::chrono::milliseconds{60000};
#endif
    }

    std::string uniqueName(const char* const suffix)
    {
        return std::string{"mpcabi_readme_"} + suffix + "_" +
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

    class ProcessGuard final
    {
      public:
        ProcessGuard(std::initializer_list<std::string> arguments)
            : process_{gPeerExecutable, arguments}, stopped_{false}
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{1500});
        }

        ~ProcessGuard() noexcept
        {
            if (!stopped_)
            {
                process_.terminate();
            }
        }

        ProcessGuard(const ProcessGuard&) = delete;
        ProcessGuard& operator=(const ProcessGuard&) = delete;

        void waitSuccessful(const char* const label)
        {
            requireSuccessfulExit(process_, label);
            stopped_ = true;
        }

      private:
        mpcabi::test::ChildProcess process_;
        bool stopped_;
    };
} // namespace

TEST(ReadmeExamples, TrivialTypesRunEndToEnd)
{
    const std::string endpoint = uniqueName("trivial");
    ProcessGuard server{{"trivial-server", endpoint}};
    mpcabi::test::ChildProcess client{gPeerExecutable, {"trivial-client", endpoint}};
    requireSuccessfulExit(client, "trivial client");
    server.waitSuccessful("trivial server");
}

TEST(ReadmeExamples, StringHeapStackCallbackProxyRunEndToEnd)
{
    if (!mpcabi::heap::faultMappingBackendAvailable())
    {
        return;
    }
    const std::string ownerEndpoint = uniqueName("owner");
    const std::string proxyEndpoint = uniqueName("proxy");
    const std::string heapName = uniqueName("heap");

    ProcessGuard owner{{"owner-server", ownerEndpoint, heapName}};
    ProcessGuard proxy{{"proxy-server", proxyEndpoint, ownerEndpoint, heapName}};
    mpcabi::test::ChildProcess client{gPeerExecutable, {"string-client", proxyEndpoint, heapName}};
    requireSuccessfulExit(client, "string client");
    proxy.waitSuccessful("proxy server");
    owner.waitSuccessful("owner server");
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
