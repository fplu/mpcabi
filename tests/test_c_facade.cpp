// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// mpcabi_c_facade_tests <server> <command> [arguments...]: runs the server of the C facade example on an endpoint of
// its own and the command with that endpoint as its last argument, and exits 0 when both exited 0.

#include "support/process.hpp"
#include "support/shared_memory_cleanup.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mpcabi/os/liveness.hpp>
#include <string>
#include <vector>

namespace
{
    using Clock = std::chrono::steady_clock;

    /// Below the 180 s TIMEOUT of the entries, so the harness reports a hang and cleans up itself. A Python entry may
    /// spend some of it on uv's first download of CPython.
    constexpr std::chrono::seconds Timeout{150};

    std::chrono::milliseconds remaining(const Clock::time_point deadline) noexcept
    {
        return (std::max)(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()),
                          std::chrono::milliseconds{0});
    }

    /// Whether `result` is an exit with code 0 before the deadline; otherwise prints why not.
    bool succeeded(const mpcabi::test::ProcessResult& result, const char* const label) noexcept
    {
        if (!result.exited)
        {
            std::fprintf(stderr, "the %s did not exit within %lld s\n", label, static_cast<long long>(Timeout.count()));
            return false;
        }
        if (result.exitCode != EXIT_SUCCESS)
        {
            std::fprintf(stderr, "the %s exited with code %d\n", label, result.exitCode);
            return false;
        }
        return true;
    }
} // namespace

int main(const int argc, char** const argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "usage: mpcabi_c_facade_tests <server> <command> [arguments...]\n");
        return EXIT_FAILURE;
    }
    // The process id and the clock tell apart the entries that run at once and the runs that left objects behind.
    const std::string endpoint =
        "mpcabi_facade_" + std::to_string(mpcabi::os::currentProcessIdentity().processId) + "_" +
        std::to_string(static_cast<unsigned long long>(Clock::now().time_since_epoch().count()) % 1000000000ULL);
    std::vector<std::string> arguments(argv + 3, argv + argc);
    arguments.push_back(endpoint);
    try
    {
        mpcabi::test::ChildProcess server{argv[1], std::vector<std::string>{endpoint}};
        mpcabi::test::ChildProcess command{argv[2], arguments};
        const Clock::time_point deadline = Clock::now() + Timeout;
        // The server exits once its client disconnected, by closing or by exiting.
        if (succeeded(command.waitForExit(remaining(deadline)), "command") &&
            succeeded(server.waitForExit(remaining(deadline)), "server"))
        {
            return EXIT_SUCCESS;
        }
    }
    catch (const std::exception& exception)
    {
        std::fprintf(stderr, "mpcabi_c_facade_tests failed: %s\n", exception.what());
    }
    // The destructors terminated the processes still running, which cannot remove their shared objects.
    mpcabi::test::unlinkSharedMemoryObjectsWithPrefix(endpoint);
    return EXIT_FAILURE;
}
