// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Runs the minimal and tutorial examples as the getting-started page does: server and client start at once on an
// endpoint of their own, both exit with 0, and the client prints its expected_output.txt.

#include "support/process.hpp"
#include "support/shared_memory_cleanup.hpp"
#include "support/test_main.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
    /// The paths of one example, from the command line.
    struct Example final
    {
        std::string server;
        std::string client;
        std::string expectedOutput;
    };

    Example gMinimal{};
    Example gTutorial{};

    /// Per child, well below the TIMEOUT of the ctest entry, so the test reports a hang and cleans up.
    constexpr std::chrono::seconds ChildTimeout{30};

    std::string uniqueName(const char* const prefix)
    {
        return std::string{prefix} + "_" +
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

    void require(const bool condition, const std::string& message)
    {
        if (!condition)
        {
            throw std::runtime_error{message};
        }
    }

    void runExample(const Example& example, const char* const prefix)
    {
        const std::string endpoint = uniqueName(prefix);
        const std::string outputPath = (std::filesystem::temp_directory_path() / (endpoint + ".txt")).string();
        mpcabi::test::ChildProcess server{example.server, std::vector<std::string>{endpoint}};
        mpcabi::test::ChildProcess client{example.client, std::vector<std::string>{endpoint}, outputPath};
        const mpcabi::test::ProcessResult clientResult = client.waitForExit(ChildTimeout);
        const mpcabi::test::ProcessResult serverResult = server.waitForExit(ChildTimeout);
        const std::string output = readText(outputPath);
        static_cast<void>(std::remove(outputPath.c_str()));
        if ((!clientResult.exited) || (!serverResult.exited))
        {
            client.terminate();
            server.terminate();
            mpcabi::test::unlinkSharedMemoryObjectsWithPrefix(endpoint);
        }
        require(clientResult.exited, "the client did not exit within the timeout");
        require(clientResult.exitCode == EXIT_SUCCESS,
                "the client exited with " + std::to_string(clientResult.exitCode) + " after printing:\n" + output);
        require(serverResult.exited, "the server did not exit within the timeout");
        require(serverResult.exitCode == EXIT_SUCCESS,
                "the server exited with " + std::to_string(serverResult.exitCode));
        const std::string expected = readText(example.expectedOutput);
        require(output == expected, "the client printed:\n" + output + "instead of:\n" + expected);
    }
} // namespace

TEST(MinimalExample, PrintsTheSumAndStopsTheServer)
{
    runExample(gMinimal, "mpcabi_minimal");
}

TEST(TutorialExample, PrintsEachStep)
{
    runExample(gTutorial, "mpcabi_tutorial");
}

int mpcabi::test::prepare(int argc, char** argv)
{
    if (argc != 7)
    {
        std::fprintf(stderr, "usage: mpcabi_example_tests <minimal server> <minimal client> <minimal output> "
                             "<tutorial server> <tutorial client> <tutorial output>\n");
        return EXIT_FAILURE;
    }
    gMinimal = Example{argv[1], argv[2], argv[3]};
    gTutorial = Example{argv[4], argv[5], argv[6]};
    return RunTests;
}
