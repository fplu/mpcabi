// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The server of the C facade: serves add and count on its endpoint until its first client disconnects, by closing or
// by exiting.

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mpcabi/rpc.hpp>
#include <mutex>

namespace
{
    namespace rpc = mpcabi::rpc;

    using OnValue = void (*)(std::int32_t value);

    /// Stubs of OnValue: registrations at once, within MPCABI_MAX_CALLBACK_SLOT_COUNT.
    constexpr std::size_t StubCount = (std::min)(rpc::MaxCallbackSlotCount, std::size_t{4U});

    std::int64_t add(const std::int32_t left, const std::int32_t right)
    {
        return std::int64_t{left} + right;
    }

    /// Calls the client's callback with 1, 2, ..., `last` while the client waits in this call.
    void countTo(const std::int32_t last, const OnValue onValue)
    {
        for (std::int32_t value = 0; value < last; ++value)
        {
            onValue(value + 1);
        }
    }
} // namespace

int main(const int argc, char** const argv)
{
    if (argc != 2)
    {
        std::fprintf(stderr, "usage: mpcabi_c_facade_server <endpoint>\n");
        return EXIT_FAILURE;
    }
    try
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool disconnected = false;

        rpc::FunctionCollection functions;
        functions.bind("add", &add);
        functions.bind("count", &countTo);
        rpc::ServerOptions options{};
        options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnValue, StubCount>{"facade.OnValue"}};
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
    catch (const rpc::RpcError& error)
    {
        std::fprintf(stderr, "the facade server failed with code %d: %s\n", static_cast<int>(error.code()),
                     error.what());
    }
    catch (const std::exception& exception)
    {
        std::fprintf(stderr, "the facade server failed: %s\n", exception.what());
    }
    return EXIT_FAILURE;
}
