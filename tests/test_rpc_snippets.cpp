// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The examples that the rpc API documentation shows (\snippet test_rpc_snippets.cpp <region>): each region compiles
// and runs here.

#include "support/transport_harness.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <gtest/gtest.h>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <string>

//! [traits]
namespace
{
    /// Bytes of the caller, which the server reads.
    struct Bytes final
    {
        const unsigned char* data;
        std::size_t size;
    };
} // namespace

namespace mpcabi::rpc
{
    // The bytes travel in the stack of the call; the server gets a pointer to them there.
    template <>
    struct IpcTypeTraits<Bytes>
    {
        static constexpr TransferKind Kind = TransferKind::Custom;

        struct Adapter final
        {
            static void writeArgument(CallWriter& writer, const Bytes& bytes)
            {
                writer.write(writer.pushArray(bytes.data, bytes.size));
            }

            static Bytes readArgument(CallReader& reader)
            {
                const auto address = reader.read<RemoteStackAddress<unsigned char>>();
                return Bytes{reader.pointer(address), address.count()};
            }
        };
    };
} // namespace mpcabi::rpc
//! [traits]

//! [policy]
namespace
{
    using Status = int (*)(int) noexcept;
} // namespace

namespace mpcabi::rpc
{
    // A failed call through a Status pointer returns -1, which its callers read as an error.
    template <>
    struct CallbackPolicy<Status>
    {
        static int onFailure(LastErrorCode /*code*/, const char* /*message*/) noexcept
        {
            return -1;
        }
    };
} // namespace mpcabi::rpc
//! [policy]

namespace
{
    std::int32_t add(const std::int32_t left, const std::int32_t right)
    {
        return left + right;
    }

    std::uint32_t sum(const Bytes bytes)
    {
        std::uint32_t total = 0U;
        for (std::size_t index = 0U; index < bytes.size; ++index)
        {
            total += bytes.data[index];
        }
        return total;
    }

    int check(const int value) noexcept
    {
        return value;
    }

    //! [manual server]
    // The server reads the string that the caller pushed.
    std::uint32_t length(const mpcabi::rpc::RemoteStackAddress<char> text)
    {
        return static_cast<std::uint32_t>(std::strlen(mpcabi::rpc::currentCString(text)));
    }
    //! [manual server]

    /// Reports two lines through the client's callback.
    void report(void (*const onLine)(const char* line))
    {
        onLine("first ");
        onLine("second");
    }
} // namespace

TEST(RpcSnippets, ServerAndClient)
{
    const std::string name = mpcabi::test::uniqueEndpoint("snippets");
    const char* const endpoint = name.c_str();
    //! [server]
    mpcabi::rpc::FunctionCollection functions;
    functions.bind("add", &add);
    mpcabi::rpc::Server server{endpoint, functions};
    //! [server]
    int result = 0;
    //! [client]
    try
    {
        mpcabi::rpc::Client client = mpcabi::rpc::connect(endpoint);
        const auto remoteAdd = client.get<std::int32_t (*)(std::int32_t, std::int32_t)>("add");
        result = remoteAdd(2, 3);
        std::printf("2 + 3 = %d\n", result);
    }
    catch (const mpcabi::rpc::RpcError& error)
    {
        std::printf("the call failed with code %d: %s\n", static_cast<int>(error.code()), error.what());
    }
    //! [client]
    EXPECT_EQ(result, 5);
    server.requestStop();
    server.run();
}

TEST(RpcSnippets, Errors)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("snippeterrors");
    mpcabi::clearLastError();
    //! [errors]
    mpcabi::rpc::ConnectOptions options{};
    options.handshakeTimeout = std::chrono::milliseconds{100};
    try
    {
        mpcabi::rpc::Client client = mpcabi::rpc::connect(endpoint.c_str(), options);
        std::printf("%d\n", client.get<int (*)(int, int)>("add")(40, 2));
    }
    catch (const mpcabi::rpc::RpcError& error)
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

TEST(RpcSnippets, TraitsAndPolicy)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("snippettraits");
    mpcabi::rpc::FunctionCollection functions;
    functions.bind("sum", &sum);
    functions.bind("check", &check);
    const mpcabi::rpc::Server server{endpoint.c_str(), functions};
    mpcabi::rpc::Client client = mpcabi::rpc::connect(endpoint.c_str());
    const unsigned char bytes[] = {1U, 2U, 3U};
    EXPECT_EQ(client.get<std::uint32_t (*)(Bytes)>("sum")(Bytes{bytes, sizeof bytes}), 6U);
    EXPECT_EQ(client.get<Status>("check")(4), 4);
    EXPECT_EQ(client.get<Status>("missing")(4), -1);
    mpcabi::clearLastError();
}

TEST(RpcSnippets, ManualCalls)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("snippetmanual");
    mpcabi::rpc::FunctionCollection functions;
    functions.bind("length", &length);
    const mpcabi::rpc::Server server{endpoint.c_str(), functions};
    mpcabi::rpc::Client client = mpcabi::rpc::connect(endpoint.c_str());
    //! [manual]
    mpcabi::rpc::ManualCall<std::uint32_t> call{client, "length"};
    const std::uint32_t five = call.invoke(call.pushCString("hello"));
    // The same through a function that writes its argument itself.
    const auto lengthOf = client.getManual<std::uint32_t (*)(const char*)>(
        "length", [](mpcabi::rpc::ManualCall<std::uint32_t>& manual, const char* const text)
        { return manual.invoke(manual.pushCString(text)); });
    const std::uint32_t three = lengthOf("abc");
    //! [manual]
    EXPECT_EQ(five, 5U);
    EXPECT_EQ(three, 3U);
}

TEST(RpcSnippets, Callbacks)
{
    const std::string name = mpcabi::test::uniqueEndpoint("snippetcallback");
    const char* const endpoint = name.c_str();
    //! [callback]
    // The server offers 4 stubs of OnLine, so 4 registrations at once; the string travels with a copy.
    using OnLine = void (*)(const char* line);
    mpcabi::rpc::ServerOptions options{};
    options.callbackStubs =
        mpcabi::rpc::CallbackStubs{mpcabi::rpc::CallbackStubSet<OnLine, 4>{"OnLine", mpcabi::rpc::CopyCString<0>{}}};
    mpcabi::rpc::FunctionCollection functions;
    functions.bind("report", &report);
    mpcabi::rpc::Server server{endpoint, functions, options};

    // The client's handler runs on this thread while report() calls it.
    mpcabi::rpc::Client client = mpcabi::rpc::connect(endpoint);
    std::string lines;
    const OnLine onLine =
        client.registerCallback<OnLine>("OnLine", [&lines](mpcabi::rpc::CallbackCall& call, const char* const line)
                                        { lines += call.copyCString(line); });
    client.get<void (*)(OnLine)>("report")(onLine);
    //! [callback]
    EXPECT_TRUE(lines == "first second");
    //! [guard]
    {
        // The registration lasts as long as its guard.
        const mpcabi::rpc::CallbackGuard<OnLine> guard = client.registerCallbackWithGuard<OnLine>(
            "OnLine",
            [&lines](mpcabi::rpc::CallbackCall& call, const char* const line) { lines += call.copyCString(line); });
        client.get<void (*)(OnLine)>("report")(guard.get());
    }
    //! [guard]
    EXPECT_TRUE(lines == "first secondfirst second");
    EXPECT_EQ(client.stats().registrations, 1U);
}
