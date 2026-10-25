// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The 0.1.0 code of docs/migration.md, which replaces the 0.17 code that the page shows.

#include "../support/heap_fault_backend.hpp"
#include "../support/transport_harness.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <gtest/gtest.h>
#include <mpcabi/heap.hpp>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <mutex>
#include <string>
#include <thread>

namespace
{
    namespace rpc = mpcabi::rpc;

    // The callback types of this file; no other file of the executable binds them.
    using OnProgress = void (*)(std::uint64_t percent);
    using OnReady = void (*)(std::uint8_t code);

    int add(const int left, const int right)
    {
        return left + right;
    }

    // Calls the client's handler while the client waits in this call.
    void work(const OnProgress onProgress)
    {
        onProgress(100U);
    }

    std::size_t length(const rpc::RemoteStackAddress<char> text)
    {
        return std::strlen(rpc::currentCString(text));
    }

    // Fills the caller's buffer, which mpcabi copies back.
    void fill(const rpc::RemoteStackAddress<std::uint32_t> values)
    {
        std::uint32_t* const data = rpc::currentStackPointer(values);
        for (std::size_t index = 0U; index < values.count(); ++index)
        {
            data[index] = static_cast<std::uint32_t>(index) + 1U;
        }
    }

    std::mutex gReadyMutex;
    OnReady gKeptReady = nullptr;
    std::thread::id gWhereThread{};

    void keep(const OnReady onReady)
    {
        const std::lock_guard<std::mutex> lock{gReadyMutex};
        gKeptReady = onReady;
    }

    // Records the thread that runs it.
    void where()
    {
        const std::lock_guard<std::mutex> lock{gReadyMutex};
        gWhereThread = std::this_thread::get_id();
    }

    std::string uniqueName(const char* const prefix)
    {
        return mpcabi::test::uniqueEndpoint(prefix);
    }
} // namespace

TEST(DocMigration, ServerAndClientOfTheNewApi)
{
    const std::string name = uniqueName("dmig_api");
    const char* const endpoint = name.c_str();
    //! [server]
    rpc::FunctionCollection functions;
    functions.bind("add", &add);
    functions.bind("work", &work);
    rpc::ServerOptions options{};
    options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnProgress, 4>{"OnProgress"}};
    rpc::Server server{endpoint, functions, options};
    //! [server]
    std::uint64_t progress = 0U;
    {
        //! [client]
        rpc::Client client = rpc::connect(endpoint);
        const auto remoteAdd = client.get<int (*)(int, int)>("add");
        const int sum = remoteAdd(40, 2);
        const rpc::CallbackGuard<OnProgress> onProgress = client.registerCallbackWithGuard<OnProgress>(
            "OnProgress", [&progress](rpc::CallbackCall&, const std::uint64_t percent) { progress = percent; });
        client.get<void (*)(OnProgress)>("work")(onProgress.get());
        //! [client]
        EXPECT_EQ(sum, 42);
    }
    EXPECT_EQ(progress, 100U);
    server.requestStop();
    server.run();
}

TEST(DocMigration, ManualCallsTakeTheClient)
{
    const std::string endpoint = uniqueName("dmig_manual");
    rpc::FunctionCollection functions;
    functions.bind("length", &length);
    functions.bind("fill", &fill);
    const rpc::Server server{endpoint.c_str(), functions};
    rpc::Client client = rpc::connect(endpoint.c_str());
    //! [manual]
    rpc::ManualCall<std::size_t> call{client, "length"};
    const std::size_t five = call.invoke(call.pushCString("hello"));

    std::uint32_t values[4] = {};
    const auto remoteFill = client.getManual<void (*)(std::uint32_t*, std::size_t)>(
        "fill", [](rpc::ManualCall<void>& manual, std::uint32_t* const buffer, const std::size_t count)
        { manual.invoke(manual.pushOutput(buffer, count)); });
    remoteFill(values, 4U); // values holds 1 2 3 4
    //! [manual]
    EXPECT_EQ(five, 5U);
    EXPECT_EQ(values[3], 4U);
}

TEST(DocMigration, EveryRpcFailureIsAnRpcError)
{
    const std::string endpoint = uniqueName("dmig_errors");
    mpcabi::clearLastError();
    //! [errors]
    rpc::ConnectOptions options{};
    options.handshakeTimeout = std::chrono::milliseconds{100};
    try
    {
        rpc::Client client = rpc::connect(endpoint.c_str(), options);
        std::printf("%d\n", client.get<int (*)(int, int)>("add")(40, 2));
    }
    catch (const rpc::RpcError& error)
    {
        // Branch on the code; the text may change in any release.
        if (error.code() == mpcabi::LastErrorCode::Timeout)
        {
            std::fprintf(stderr, "no server: %s\n", error.what());
        }
    }
    //! [errors]
    // A thrown failure is also the thread's last error.
    EXPECT_TRUE(mpcabi::lastErrorCode() == mpcabi::LastErrorCode::Timeout);
    mpcabi::clearLastError();
}

TEST(DocMigration, HeapMallocReturnsNullInsteadOfThrowing)
{
    if (mpcabi::test::skipWithoutFaultBackend("DocMigration.HeapMallocReturnsNullInsteadOfThrowing"))
    {
        return;
    }
    const std::string name = uniqueName("dmig_heap");
    //! [heap]
    mpcabi::heap::ServerHeap heap{name.c_str(), 262144U, 65536U, 4U};
    void* const block = heap.malloc(1048576U); // more than one segment holds
    if (block == nullptr)
    {
        std::fprintf(stderr, "%s\n", mpcabi::lastErrorMessage());
    }
    //! [heap]
    EXPECT_TRUE(block == nullptr);
    EXPECT_TRUE(mpcabi::lastErrorCode() == mpcabi::LastErrorCode::InvalidArgument);
    mpcabi::clearLastError();
}

TEST(DocMigration, CallInsideAnAsynchronousCallbackRunsOnTheFiringThread)
{
    const std::string endpoint = uniqueName("dmig_nested");
    rpc::FunctionCollection functions;
    functions.bind("keep", &keep);
    functions.bind("where", &where);
    rpc::ServerOptions options{};
    options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnReady, 1>{"OnReady"}};
    const rpc::Server server{endpoint.c_str(), functions, options};
    rpc::Client client = rpc::connect(endpoint.c_str());
    const auto remoteWhere = client.get<void (*)()>("where");
    const rpc::CallbackGuard<OnReady> onReady = client.registerCallbackWithGuard<OnReady>(
        "OnReady", [remoteWhere](rpc::CallbackCall&, std::uint8_t) { remoteWhere(); });
    client.get<void (*)(OnReady)>("keep")(onReady.get());
    std::thread::id firingThread{};
    // A thread of the server process fires the kept callback; the handler's call of where() runs on that thread.
    std::thread firing{[&firingThread]
                       {
                           firingThread = std::this_thread::get_id();
                           OnReady kept = nullptr;
                           {
                               const std::lock_guard<std::mutex> lock{gReadyMutex};
                               kept = gKeptReady;
                           }
                           kept(1U);
                       }};
    firing.join();
    const std::lock_guard<std::mutex> lock{gReadyMutex};
    EXPECT_TRUE(gWhereThread == firingThread);
}
