// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// mpcabi_shared_library_peer <endpoint>: the server of the first two shared-library cases. "threadId" returns the
// thread that serves the call; "outer" calls the client's callback back, then returns its own thread. The peer stops
// once its client disconnected.

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <mpcabi/rpc.hpp>
#include <mutex>
#include <thread>

namespace
{
    namespace rpc = mpcabi::rpc;

    using Nested = void (*)();

    std::uint64_t threadId()
    {
        return std::hash<std::thread::id>{}(std::this_thread::get_id());
    }

    std::uint64_t outer(const Nested nested)
    {
        nested();
        return threadId();
    }
} // namespace

int main(const int argc, char** const argv)
{
    if (argc != 2)
    {
        std::fprintf(stderr, "usage: mpcabi_shared_library_peer <endpoint>\n");
        return EXIT_FAILURE;
    }
    try
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool disconnected = false;

        rpc::FunctionCollection functions;
        functions.bind("threadId", &threadId);
        functions.bind("outer", &outer);
        rpc::ServerOptions options{};
        options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<Nested, 1U>{"plugin.Nested"}};
        // A hook must not call mpcabi, so it only wakes main(), which stops the server.
        options.onDisconnect =
            [&mutex, &changed, &disconnected](rpc::ConnectionId, const rpc::ReleasedCallback*, std::size_t)
        {
            const std::lock_guard<std::mutex> lock{mutex};
            disconnected = true;
            changed.notify_one();
        };
        rpc::Server server{argv[1], functions, options};
        {
            std::unique_lock<std::mutex> lock{mutex};
            changed.wait(lock, [&disconnected] { return disconnected; });
        }
        server.requestStop();
        server.run();
        return EXIT_SUCCESS;
    }
    catch (const std::exception& exception)
    {
        std::fprintf(stderr, "mpcabi_shared_library_peer failed: %s\n", exception.what());
    }
    return EXIT_FAILURE;
}
