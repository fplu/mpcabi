// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The vector_math example: both clients, the remote API in this process, and the server's checks through its wire API.

#include "support/heap_fault_backend.hpp"
#include "support/process.hpp"
#include "support/shared_memory_cleanup.hpp"
#include "support/test_main.hpp"
#include "vector_math.hpp"
#include "vector_math_engine.hpp"
#include "vector_math_wire.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <typeinfo>
#include <vector>

#if !defined(_WIN32)
#include <csignal>
#endif

namespace
{
    namespace rpc = mpcabi::rpc;
    namespace wire = vector_math::wire;

    std::string gLocalClientExecutable{};
    std::string gRemoteClientExecutable{};
    std::string gRemoteServerExecutable{};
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

    /// A prefix of the shared objects of one test; its endpoint and heap add a suffix.
    std::string uniqueName(const char* const suffix)
    {
        return std::string{"mpcabi_vector_math_"} + suffix + "_" +
               std::to_string(
                   static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
                   1000000000ULL);
    }

    std::string temporaryFile(const std::string& name)
    {
        return (std::filesystem::temp_directory_path() / (name + ".txt")).string();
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

    void requireSuccessfulExit(mpcabi::test::ChildProcess& process, const std::string& label)
    {
        const mpcabi::test::ProcessResult result = process.waitForExit(ChildTimeout);
        require(result.exited, label + " timed out");
        require(result.exitCode == EXIT_SUCCESS, label + " failed with exit code " + std::to_string(result.exitCode));
    }

    /// Runs a client of the example and compares what it printed with expected_output.txt.
    void runClient(const std::string& executable, const std::vector<std::string>& arguments, const std::string& label)
    {
        const std::string outputPath = temporaryFile(uniqueName("output"));
        mpcabi::test::ChildProcess client{executable, arguments, outputPath};
        const mpcabi::test::ProcessResult result = client.waitForExit(ChildTimeout);
        const std::string output = readText(outputPath);
        static_cast<void>(std::remove(outputPath.c_str()));
        require(result.exited, label + " timed out");
        require(result.exitCode == EXIT_SUCCESS, label + " failed with exit code " + std::to_string(result.exitCode));
        require(output == readText(gExpectedOutput), label + " printed:\n" + output);
    }

    /// Fails unless `call` throws exactly `TException`.
    template <typename TException, typename TCall>
    void requireThrowsExactly(const TCall& call, const std::string& label)
    {
        try
        {
            call();
        }
        catch (const std::exception& error)
        {
            require(typeid(error) == typeid(TException),
                    label + " threw " + typeid(error).name() + ": " + error.what());
            return;
        }
        throw std::runtime_error{label + " did not throw"};
    }

    /// The server on an endpoint and a heap of its own, its output in a file. Unless waitSuccessful() saw it exit, the
    /// destructor terminates it and removes the shared objects of its prefix, which it can no longer remove itself.
    class ServerProcess final
    {
      public:
        explicit ServerProcess(const char* const suffix)
            : prefix_{uniqueName(suffix)}, endpoint_{prefix_ + "_endpoint"}, heap_{prefix_ + "_heap"},
              output_{temporaryFile(prefix_)},
              process_{gRemoteServerExecutable, std::vector<std::string>{endpoint_, heap_}, output_}, stopped_{false}
        {
        }

        ~ServerProcess() noexcept
        {
            if (!stopped_)
            {
                process_.terminate();
                mpcabi::test::unlinkSharedMemoryObjectsWithPrefix(prefix_);
            }
            static_cast<void>(std::remove(output_.c_str()));
        }

        ServerProcess(const ServerProcess&) = delete;
        ServerProcess& operator=(const ServerProcess&) = delete;

        const std::string& prefix() const noexcept
        {
            return prefix_;
        }

        const char* endpoint() const noexcept
        {
            return endpoint_.c_str();
        }

        const char* heap() const noexcept
        {
            return heap_.c_str();
        }

        mpcabi::test::ChildProcess& process() noexcept
        {
            return process_;
        }

        /// Waits for the exit with code 0 and returns what the server printed.
        std::string waitSuccessful()
        {
            requireSuccessfulExit(process_, "the server");
            stopped_ = true;
            return readText(output_);
        }

      private:
        std::string prefix_;
        std::string endpoint_;
        std::string heap_;
        std::string output_;
        mpcabi::test::ChildProcess process_;
        bool stopped_;
    };

    /// The remote API of this process, connected to `server`; the destructor stops the server and calls shutdown().
    class RemoteSession final
    {
      public:
        RemoteSession(const ServerProcess& server, const vector_math::OnRange onRange,
                      const vector_math::Predicate predicate)
        {
            vector_math::ClientConfig config{};
            config.endpoint = server.endpoint();
            config.heapName = server.heap();
            config.onRange = onRange;
            config.predicate = predicate;
            // initialize() waits for the server.
            vector_math::initialize(config);
        }

        ~RemoteSession() noexcept
        {
            vector_math::request_server_shutdown();
            vector_math::shutdown();
        }

        RemoteSession(const RemoteSession&) = delete;
        RemoteSession& operator=(const RemoteSession&) = delete;
    };

    int registeredRangeVisitor(const std::uint32_t* const values, const std::size_t count) noexcept
    {
        static_cast<void>(values);
        static_cast<void>(count);
        return 1;
    }

    int unregisteredRangeVisitor(const std::uint32_t* const values, const std::size_t count) noexcept
    {
        static_cast<void>(values);
        static_cast<void>(count);
        // Not the body of registeredRangeVisitor: MSVC Release links with identical COMDAT folding (/OPT:ICF), which
        // gives functions with the same code the same address.
        return 0;
    }

    int registeredPredicate(const std::uint32_t value) noexcept
    {
        return value == 303U ? 1 : 0;
    }

    int unregisteredPredicate(const std::uint32_t value) noexcept
    {
        // Not the body of registeredPredicate, for the same reason.
        return value == 304U ? 1 : 0;
    }

    int throwingRangeVisitor(const std::uint32_t* const values, const std::size_t count)
    {
        static_cast<void>(values);
        static_cast<void>(count);
        throw std::runtime_error{"range visitor failed"};
    }

    /// Holds the first call of pausingRangeVisitor until release().
    struct Pause final
    {
        std::mutex mutex;
        std::condition_variable changed;
        std::size_t calls = 0U;
        bool released = false;

        void release()
        {
            const std::lock_guard<std::mutex> lock{mutex};
            released = true;
            changed.notify_all();
        }

        /// Whether the visitor ran within 10 s.
        bool waitForFirstCall()
        {
            std::unique_lock<std::mutex> lock{mutex};
            return changed.wait_for(lock, std::chrono::seconds{10}, [this] { return calls != 0U; });
        }
    };

    Pause gPause;

    int pausingRangeVisitor(const std::uint32_t* const values, const std::size_t count)
    {
        static_cast<void>(values);
        static_cast<void>(count);
        std::unique_lock<std::mutex> lock{gPause.mutex};
        ++gPause.calls;
        gPause.changed.notify_all();
        return gPause.changed.wait_for(lock, std::chrono::seconds{10}, [] { return gPause.released; }) ? 1 : 0;
    }

#if !defined(_WIN32)
    void requireSignalStopsTheServer(const int number, const char* const suffix)
    {
        ServerProcess server{suffix};
        // The listener exists once the server blocked its signals.
        rpc::Client client = rpc::connect(server.endpoint());
        server.process().sendSignal(number);
        static_cast<void>(server.waitSuccessful());
        client.close();
        require(mpcabi::test::countSharedMemoryObjectsWithPrefix(server.prefix()) == 0U,
                std::string{"shared objects of "} + server.prefix() + " are left");
    }
#endif
} // namespace

TEST(VectorMathExample, RemoteApiReportsUseBeforeInitialize)
{
    vector_math::shutdown();

    EXPECT_THROW(static_cast<void>(vector_math::length(nullptr)), std::runtime_error);
    EXPECT_THROW(static_cast<void>(vector_math::get_at(nullptr, 0U)), std::runtime_error);
    EXPECT_THROW(static_cast<void>(vector_math::load_range(nullptr, 0U, 1U)), std::runtime_error);
    EXPECT_THROW(static_cast<void>(vector_math::get_metadata(nullptr)), std::runtime_error);
}

TEST(VectorMathExample, RemoteApiReportsUseAfterShutdown)
{
    vector_math::shutdown();

    EXPECT_THROW(static_cast<void>(vector_math::sum_buffer(nullptr, 0U)), std::runtime_error);
    EXPECT_THROW(static_cast<void>(vector_math::compare_ranges(nullptr, 0U, nullptr, 0U, 0U)), std::runtime_error);
}

TEST(VectorMathExample, RemoteClientRejectsUnregisteredCallbacks)
{
    if (mpcabi::test::skipWithoutFaultBackend("VectorMathExample.RemoteClientRejectsUnregisteredCallbacks"))
    {
        return;
    }
    ServerProcess server{"callback"};
    {
        const RemoteSession session{server, &registeredRangeVisitor, &registeredPredicate};
        const vector_math::VectorFile file = vector_math::open_vector("alpha.vec2d");
        EXPECT_THROW(static_cast<void>(vector_math::visit_ranges_until(file, 4U, &unregisteredRangeVisitor)),
                     std::invalid_argument);
        EXPECT_THROW(static_cast<void>(vector_math::find_first(file, &unregisteredPredicate)), std::invalid_argument);
        vector_math::close_vector(file);
    }
    static_cast<void>(server.waitSuccessful());
}

TEST(VectorMathExample, EngineFreesVisitedRangeWhenVisitorThrows)
{
    vector_math::engine::initialize_local();
    vector_math::VectorFile file = vector_math::engine::open_vector("alpha.vec2d");
    try
    {
        EXPECT_THROW(static_cast<void>(vector_math::engine::visit_ranges_until(file, 4U, &throwingRangeVisitor)),
                     std::runtime_error);
    }
    catch (...)
    {
        vector_math::engine::close_vector(file);
        vector_math::engine::shutdown();
        throw;
    }
    vector_math::engine::close_vector(file);
    vector_math::engine::shutdown();
}

TEST(VectorMathExample, LocalClientScenarioPasses)
{
    runClient(gLocalClientExecutable, {}, "the local client");
}

TEST(VectorMathExample, RemoteClientMatchesLocalScenario)
{
    if (mpcabi::test::skipWithoutFaultBackend("VectorMathExample.RemoteClientMatchesLocalScenario"))
    {
        return;
    }
    ServerProcess server{"remote"};
    runClient(gRemoteClientExecutable, {server.endpoint(), server.heap()}, "the remote client");
    static_cast<void>(server.waitSuccessful());
}

TEST(VectorMathExample, UnknownClosedAndForeignFilesFailWhileTheServerKeepsServing)
{
    if (mpcabi::test::skipWithoutFaultBackend(
            "VectorMathExample.UnknownClosedAndForeignFilesFailWhileTheServerKeepsServing"))
    {
        return;
    }
    ServerProcess server{"files"};
    rpc::Client owner = rpc::connect(server.endpoint());
    rpc::Client other = rpc::connect(server.endpoint());
    const auto open = owner.get<wire::OpenVector>("open_vector");
    const auto getAt = owner.get<wire::GetAt>("get_at");
    const auto close = owner.get<wire::CloseVector>("close_vector");
    const auto otherGetAt = other.get<wire::GetAt>("get_at");
    const auto otherClose = other.get<wire::CloseVector>("close_vector");

    wire::FileId file = 0U;
    std::uint32_t value = 0U;
    require(open(wire::Text{"alpha.vec2d"}, {&file, 1U}) == wire::Status::Ok, "open alpha");
    require(otherGetAt(file, 5U, {&value, 1U}) == wire::Status::InvalidArgument, "get_at of another client's file");
    require(otherClose(file) == wire::Status::InvalidArgument, "close of another client's file");
    require(getAt(file + 1000U, 5U, {&value, 1U}) == wire::Status::InvalidArgument, "get_at of an unknown file");
    require((getAt(file, 5U, {&value, 1U}) == wire::Status::Ok) && (value == 101U), "get_at of the open file");
    require(close(file) == wire::Status::Ok, "close");
    require(getAt(file, 5U, {&value, 1U}) == wire::Status::InvalidArgument, "get_at of a closed file");
    require(close(file) == wire::Status::InvalidArgument, "second close");
    wire::FileId next = 0U;
    require(open(wire::Text{"beta.vec2d"}, {&next, 1U}) == wire::Status::Ok, "open beta");
    require(next != file, "a new file got a used id");
    require((getAt(next, 1U, {&value, 1U}) == wire::Status::Ok) && (value == 13U), "get_at of the new file");
    require(owner.get<wire::Stop>("stop")() == wire::Status::Ok, "stop");
    owner.close();
    other.close();
    static_cast<void>(server.waitSuccessful());
}

TEST(VectorMathExample, FilesCloseWhenTheirClientDisconnects)
{
    if (mpcabi::test::skipWithoutFaultBackend("VectorMathExample.FilesCloseWhenTheirClientDisconnects"))
    {
        return;
    }
    ServerProcess server{"disconnect"};
    {
        rpc::Client client = rpc::connect(server.endpoint());
        const auto open = client.get<wire::OpenVector>("open_vector");
        wire::FileId file = 0U;
        require(open(wire::Text{"alpha.vec2d"}, {&file, 1U}) == wire::Status::Ok, "open alpha");
        require(open(wire::Text{"beta.vec2d"}, {&file, 1U}) == wire::Status::Ok, "open beta");
    }
    rpc::Client stopper = rpc::connect(server.endpoint());
    require(stopper.get<wire::Stop>("stop")() == wire::Status::Ok, "stop");
    stopper.close();
    const std::string output = server.waitSuccessful();
    require(output.find("closed 2 files that connection") != std::string::npos, "the server printed:\n" + output);
}

TEST(VectorMathExample, FindFirstRunsOnAnotherThreadThanInitialize)
{
    if (mpcabi::test::skipWithoutFaultBackend("VectorMathExample.FindFirstRunsOnAnotherThreadThanInitialize"))
    {
        return;
    }
    ServerProcess server{"thread"};
    {
        const RemoteSession session{server, &registeredRangeVisitor, &registeredPredicate};
        const vector_math::VectorFile file = vector_math::open_vector("alpha.vec2d");
        std::size_t index = 0U;
        std::exception_ptr failure;
        std::thread worker{[file, &index, &failure]
                           {
                               try
                               {
                                   index = vector_math::find_first(file, &registeredPredicate);
                               }
                               catch (...)
                               {
                                   failure = std::current_exception();
                               }
                           }};
        worker.join();
        vector_math::close_vector(file);
        if (failure != nullptr)
        {
            std::rethrow_exception(failure);
        }
        require(index == 15U, "find_first found " + std::to_string(index));
    }
    static_cast<void>(server.waitSuccessful());
}

TEST(VectorMathExample, LocalAndRemoteThrowTheSameTypes)
{
    if (mpcabi::test::skipWithoutFaultBackend("VectorMathExample.LocalAndRemoteThrowTheSameTypes"))
    {
        return;
    }
    // Local: the engine, which vector_math_local.cpp forwards to.
    struct LocalFile final
    {
        vector_math::VectorFile file;

        ~LocalFile()
        {
            vector_math::engine::close_vector(file);
            vector_math::engine::shutdown();
        }
    };
    vector_math::engine::initialize_local();
    const LocalFile local{vector_math::engine::open_vector("alpha.vec2d")};
    requireThrowsExactly<std::out_of_range>([&] { static_cast<void>(vector_math::engine::get_at(local.file, 99U)); },
                                            "local get_at(99)");
    requireThrowsExactly<std::invalid_argument>([] { static_cast<void>(vector_math::engine::length(nullptr)); },
                                                "local length of no file");
    requireThrowsExactly<std::invalid_argument>(
        [&] { static_cast<void>(vector_math::engine::visit_ranges_until(local.file, 0U, &throwingRangeVisitor)); },
        "local visit in chunks of 0");
    requireThrowsExactly<std::runtime_error>(
        [&] { static_cast<void>(vector_math::engine::visit_ranges_until(local.file, 4U, &throwingRangeVisitor)); },
        "local throwing visitor");

    ServerProcess server{"errors"};
    {
        const RemoteSession session{server, &throwingRangeVisitor, &registeredPredicate};
        const vector_math::VectorFile file = vector_math::open_vector("alpha.vec2d");
        requireThrowsExactly<std::out_of_range>([&] { static_cast<void>(vector_math::get_at(file, 99U)); },
                                                "remote get_at(99)");
        requireThrowsExactly<std::invalid_argument>([] { static_cast<void>(vector_math::length(nullptr)); },
                                                    "remote length of no file");
        requireThrowsExactly<std::invalid_argument>(
            [&] { static_cast<void>(vector_math::visit_ranges_until(file, 0U, &throwingRangeVisitor)); },
            "remote visit in chunks of 0");
        requireThrowsExactly<std::runtime_error>(
            [&] { static_cast<void>(vector_math::visit_ranges_until(file, 4U, &throwingRangeVisitor)); },
            "remote throwing visitor");
        vector_math::close_vector(file);
    }
    static_cast<void>(server.waitSuccessful());
}

TEST(VectorMathExample, StopDuringAnotherClientsVisitLetsTheVisitFinish)
{
    if (mpcabi::test::skipWithoutFaultBackend("VectorMathExample.StopDuringAnotherClientsVisitLetsTheVisitFinish"))
    {
        return;
    }
    gPause.calls = 0U;
    gPause.released = false;
    ServerProcess server{"stop"};
    {
        const RemoteSession session{server, &pausingRangeVisitor, &registeredPredicate};
        const vector_math::VectorFile file = vector_math::open_vector("alpha.vec2d");
        // Another client stops the server while the first call of the visitor waits.
        std::exception_ptr failure;
        std::thread stopper{[&server, &failure]
                            {
                                try
                                {
                                    require(gPause.waitForFirstCall(), "the visitor did not run");
                                    rpc::Client other = rpc::connect(server.endpoint());
                                    require(other.get<wire::Stop>("stop")() == wire::Status::Ok, "stop");
                                }
                                catch (...)
                                {
                                    failure = std::current_exception();
                                }
                                gPause.release();
                            }};
        std::size_t visited = 0U;
        try
        {
            visited = vector_math::visit_ranges_until(file, 4U, &pausingRangeVisitor);
        }
        catch (...)
        {
            gPause.release();
            stopper.join();
            throw;
        }
        stopper.join();
        if (failure != nullptr)
        {
            std::rethrow_exception(failure);
        }
        require((visited == 16U) && (gPause.calls == 4U),
                "visited " + std::to_string(visited) + " values in " + std::to_string(gPause.calls) + " calls");
    }
    static_cast<void>(server.waitSuccessful());
}

#if !defined(_WIN32)
TEST(VectorMathExample, SigintAndSigtermStopTheServer)
{
    if (mpcabi::test::skipWithoutFaultBackend("VectorMathExample.SigintAndSigtermStopTheServer"))
    {
        return;
    }
    requireSignalStopsTheServer(SIGINT, "sigint");
    requireSignalStopsTheServer(SIGTERM, "sigterm");
}
#endif

int mpcabi::test::prepare(int argc, char** argv)
{
    if (argc != 5)
    {
        std::fprintf(stderr, "usage: mpcabi_vector_math_example_tests <local client> <remote client> <server> "
                             "<expected output>\n");
        return EXIT_FAILURE;
    }
    gLocalClientExecutable = argv[1];
    gRemoteClientExecutable = argv[2];
    gRemoteServerExecutable = argv[3];
    gExpectedOutput = argv[4];
    return RunTests;
}
