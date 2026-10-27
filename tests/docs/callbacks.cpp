// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The code of docs/guides/callbacks.md.

#include "../support/transport_harness.hpp"

#include <cstddef>
#include <gtest/gtest.h>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
    namespace rpc = mpcabi::rpc;

    //! [declare]
    // In a header that the server and the client include.
    using OnStatus = void (*)(int percent, const char* text);
    //! [declare]

    //! [run-job]
    // Calls the client's handler twice; each call returns once the handler returned.
    void run_job(const OnStatus onStatus)
    {
        onStatus(50, "half");
        onStatus(100, "done");
    }
    //! [run-job]

    //! [keep]
    std::mutex gMutex;
    OnStatus gWatcher = nullptr;

    // Keeps the client's pointer for later.
    void watch(const OnStatus onStatus)
    {
        const std::lock_guard<std::mutex> lock{gMutex};
        gWatcher = onStatus;
    }

    // Runs on any thread of the server and waits for the handler. It copies the pointer under the lock that the
    // release hooks take, and calls the copy after releasing the lock.
    void report(const int percent, const char* const text)
    {
        OnStatus watcher = nullptr;
        {
            const std::lock_guard<std::mutex> lock{gMutex};
            watcher = gWatcher;
        }
        if (watcher != nullptr)
        {
            watcher(percent, text);
        }
    }
    //! [keep]

    // Forgets a pointer that a hook reports, under the lock of report().
    void forget(const rpc::ReleasedCallback& released)
    {
        const std::lock_guard<std::mutex> lock{gMutex};
        if (released.is(gWatcher))
        {
            gWatcher = nullptr;
        }
    }

    rpc::ServerOptions serverOptions()
    {
        //! [stub-set]
        // Up to 4 OnStatus registrations at once, from all clients of every Server of this process. The string of
        // parameter 1 travels with a copy.
        rpc::ServerOptions options{};
        options.callbackStubs =
            rpc::CallbackStubs{rpc::CallbackStubSet<OnStatus, 4>{"OnStatus", rpc::CopyCString<1>{}}};
        //! [stub-set]
        options.onCallbackReleased = [](rpc::ConnectionId, const rpc::ReleasedCallback& released) { forget(released); };
        options.onDisconnect =
            [](rpc::ConnectionId, const rpc::ReleasedCallback* const released, const std::size_t count)
        {
            for (std::size_t index = 0U; index < count; ++index)
            {
                forget(released[index]);
            }
        };
        return options;
    }

    rpc::FunctionCollection functions()
    {
        rpc::FunctionCollection collection;
        collection.bind("run_job", &run_job);
        collection.bind("watch", &watch);
        return collection;
    }

    bool watcherForgotten()
    {
        return mpcabi::test::waitUntil(
            []
            {
                const std::lock_guard<std::mutex> lock{gMutex};
                return gWatcher == nullptr;
            },
            std::chrono::seconds{10});
    }

    /// The lines that a handler adds, and the threads that add them.
    class Lines final
    {
      public:
        void add(std::string line)
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            lines_.push_back(std::move(line));
            threads_.push_back(std::this_thread::get_id());
        }

        std::vector<std::string> lines() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return lines_;
        }

        std::vector<std::thread::id> threads() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return threads_;
        }

      private:
        mutable std::mutex mutex_;
        std::vector<std::string> lines_;
        std::vector<std::thread::id> threads_;
    };
} // namespace

TEST(DocCallbacks, HandlerRunsDuringTheCallOnTheCallingThread)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("dcb_run");
    const rpc::Server server{endpoint.c_str(), functions(), serverOptions()};
    rpc::Client client = rpc::connect(endpoint.c_str());
    Lines lines;
    //! [register]
    // copyCString() reads the copy of the string: `text` holds an address in the server.
    rpc::CallbackGuard<OnStatus> onStatus = client.registerCallbackWithGuard<OnStatus>(
        "OnStatus", [&lines](rpc::CallbackCall& call, const int percent, const char* const text)
        { lines.add(std::to_string(percent) + "% " + call.copyCString(text)); });
    //! [register]
    //! [pass]
    client.get<void (*)(OnStatus)>("run_job")(onStatus.get()); // the handler runs on this thread
    //! [pass]
    EXPECT_TRUE(lines.lines() == (std::vector<std::string>{"50% half", "100% done"}));
    EXPECT_TRUE(lines.threads() == (std::vector<std::thread::id>(2U, std::this_thread::get_id())));
}

TEST(DocCallbacks, KeptPointerRunsOnAThreadOfTheClientUntilItsRelease)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("dcb_keep");
    const rpc::Server server{endpoint.c_str(), functions(), serverOptions()};
    rpc::Client client = rpc::connect(endpoint.c_str());
    Lines lines;
    rpc::CallbackGuard<OnStatus> onStatus = client.registerCallbackWithGuard<OnStatus>(
        "OnStatus", [&lines](rpc::CallbackCall& call, const int percent, const char* const text)
        { lines.add(std::to_string(percent) + "% " + call.copyCString(text)); });
    //! [watch]
    client.get<void (*)(OnStatus)>("watch")(onStatus.get());
    //! [watch]
    std::thread::id firing{};
    std::thread worker{[&firing]
                       {
                           firing = std::this_thread::get_id();
                           report(30, "copied");
                       }};
    worker.join();
    EXPECT_TRUE(lines.lines() == (std::vector<std::string>{"30% copied"}));
    const std::vector<std::thread::id> threads = lines.threads();
    ASSERT_EQ(threads.size(), 1U);
    EXPECT_TRUE(threads[0] != std::this_thread::get_id());
    EXPECT_TRUE(threads[0] != firing);
    //! [release]
    onStatus.reset(); // also what the destructor does; the server's onCallbackReleased reports the pointer
    //! [release]
    EXPECT_TRUE(watcherForgotten());
    report(60, "after the release");
    EXPECT_EQ(lines.lines().size(), 1U);
}

TEST(DocCallbacks, ClosedClientsPointersReachOnDisconnect)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("dcb_close");
    const rpc::Server server{endpoint.c_str(), functions(), serverOptions()};
    rpc::Client client = rpc::connect(endpoint.c_str());
    const OnStatus stub = client.registerCallback<OnStatus>("OnStatus", [](rpc::CallbackCall&, int, const char*) {});
    client.get<void (*)(OnStatus)>("watch")(stub);
    client.close();
    EXPECT_TRUE(watcherForgotten());
}

TEST(DocCallbacks, HandlerReadsTheCopyNotTheServersAddress)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("dcb_copy");
    const rpc::Server server{endpoint.c_str(), functions(), serverOptions()};
    rpc::Client client = rpc::connect(endpoint.c_str());
    std::vector<std::string> copies;
    bool elsewhere = true;
    const rpc::CallbackGuard<OnStatus> onStatus = client.registerCallbackWithGuard<OnStatus>(
        "OnStatus",
        [&copies, &elsewhere](rpc::CallbackCall& call, int, const char* const text)
        {
            // In this one-process test the server's address is readable too; the copy lies in the call's data.
            const char* const copy = call.copyCString(text);
            elsewhere = elsewhere && (copy != text);
            copies.emplace_back(copy);
        });
    client.get<void (*)(OnStatus)>("run_job")(onStatus.get());
    EXPECT_TRUE(copies == (std::vector<std::string>{"half", "done"}));
    EXPECT_TRUE(elsewhere);
}
