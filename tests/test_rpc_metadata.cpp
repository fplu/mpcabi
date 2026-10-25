// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Metadata of the rpc API that a peer sends: callback descriptors, pointer-copy records, release
// entries and registration requests. Each test forges one field with the detail helpers, as a broken or hostile peer
// would; the request fails cleanly, and the ASan run shows that nothing reads outside the received data. The extents
// of a message are checked by B1's TransportValidation.InvalidExtentsBreakTheLink, and the copy-back flag by
// TransportCalls.CopiesArgumentsBackWhenAsked.

#include "support/transport_harness.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <memory>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <mpcabi/rpc/detail/fingerprint.hpp>
#include <mpcabi/rpc/detail/stubs.hpp>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace
{
    namespace rpc = mpcabi::rpc;
    namespace rd = mpcabi::rpc::detail;
    using mpcabi::LastErrorCode;
    using mpcabi::test::expectFailure;
    using mpcabi::test::ThrewRemoteError;
    using mpcabi::test::thrownBy;

    /// Parameters private to one callback type each.
    struct MetaToken final
    {
        std::int32_t value;
    };

    struct TextTag final
    {
        std::int32_t value;
    };

    struct ReleaseToken final
    {
        std::int32_t value;
    };

    struct NameToken final
    {
        std::int32_t value;
    };

    using OnMeta = std::int32_t (*)(MetaToken);
    using OnText = std::int32_t (*)(const char*, TextTag);
    using OnRelease = std::int32_t (*)(ReleaseToken);
    using OnName = void (*)(NameToken);
    using FireMeta = std::int32_t (*)(OnMeta, MetaToken);

    /// The callback that keepRelease() kept, for a thread of the server to call.
    std::atomic<OnRelease> gKeptRelease{nullptr};

    std::int32_t fireMeta(const OnMeta callback, const MetaToken token)
    {
        return callback(token);
    }

    std::int32_t fireText(const OnText callback)
    {
        return callback("hello", TextTag{0});
    }

    std::int32_t fireRelease(const OnRelease callback, const ReleaseToken token)
    {
        return callback(token);
    }

    void keepRelease(const OnRelease callback)
    {
        gKeptRelease.store(callback);
    }

    /// The connection of the calling client.
    rpc::ConnectionId connectionOfCall()
    {
        return rpc::currentConnection();
    }

    /// A Server on a new endpoint whose name starts with `prefix`.
    struct MetadataServer final
    {
        explicit MetadataServer(const char* const prefix, rpc::ServerOptions options = rpc::ServerOptions{})
            : endpoint{mpcabi::test::uniqueEndpoint(prefix)},
              server{endpoint.c_str(), functions(), withStubs(std::move(options))}
        {
        }

        static rpc::FunctionCollection functions()
        {
            rpc::FunctionCollection result;
            result.bind("fireMeta", &fireMeta);
            result.bind("fireText", &fireText);
            result.bind("fireRelease", &fireRelease);
            result.bind("keepRelease", &keepRelease);
            result.bind("connectionOfCall", &connectionOfCall);
            return result;
        }

        static rpc::ServerOptions withStubs(rpc::ServerOptions options)
        {
            options.callbackStubs = rpc::CallbackStubs{
                rpc::CallbackStubSet<OnMeta, 1U>{"OnMeta"},
                rpc::CallbackStubSet<OnText, 1U>{"OnText", rpc::CopyCString<0>{}},
                rpc::CallbackStubSet<OnRelease, 3U>{"OnRelease"}, rpc::CallbackStubSet<OnName, 1U>{"OnName"}};
            return options;
        }

        std::string endpoint;
        rpc::Server server;
    };

    /// Calls `name`, whose type is `T`, on `connection` from the calling thread, with `arguments` written as plain
    /// values: a callback as the CallbackArgument given.
    template <typename T, typename... TArguments>
    std::int32_t callWithValues(rd::Connection& connection, const char* const name, const TArguments&... arguments)
    {
        rd::CallStacksLease lease = rd::acquireCallStacks(connection);
        rd::CallStacks& stacks = lease.stacks();
        rpc::CallWriter writer{stacks.arguments, nullptr};
        (writer.write(arguments), ...);
        const rd::RequestHead head{rd::MessageKind::FunctionCall, name,    nullptr, 0U,
                                   rd::fingerprint<T>(),          nullptr, 0U,      0U};
        rd::call(connection, head, stacks.arguments, stacks);
        rpc::CallReader reader{stacks.result, nullptr};
        return reader.read<std::int32_t>();
    }

    /// Registers object `objectId` of `connection` for the callback type named by the `count` bytes at `name`, as a
    /// client does, and returns the server's reply.
    rd::RegistrationReply registerByHand(rd::Connection& connection, const char* const name, const std::size_t count,
                                         const std::uint64_t objectId)
    {
        rd::CallStacksLease lease = rd::acquireCallStacks(connection);
        rd::CallStacks& stacks = lease.stacks();
        rpc::CallWriter writer{stacks.arguments, nullptr};
        writer.write(writer.pushArray(name, count));
        writer.write(rd::fingerprint<OnName>());
        writer.write(objectId);
        const rd::RequestHead head{rd::MessageKind::FunctionCall,
                                   rd::RegisterCallbackFunction,
                                   nullptr,
                                   0U,
                                   rd::fingerprint<rd::RegisterCallbackSignature>(),
                                   nullptr,
                                   0U,
                                   0U};
        rd::call(connection, head, stacks.arguments, stacks);
        rpc::CallReader reader{stacks.result, nullptr};
        return reader.read<rd::RegistrationReply>();
    }

    /// What corruptNextCopy() changes in the pointer copy of the next CallbackCall.
    enum class CopyCorruption : std::uint8_t
    {
        None,

        /// The copy moves into the stack's unused middle, between the values and the data.
        OutsideTheData,

        /// The copy loses its last byte, the terminator.
        NoTerminator
    };

    std::atomic<CopyCorruption> gCopyCorruption{CopyCorruption::None};

    /// messageWritten hook: applies the armed corruption to the next CallbackCall with one pointer copy, as a broken
    /// server would.
    void corruptNextCopy(rd::MessageHeader& header) noexcept
    {
        CopyCorruption corruption = gCopyCorruption.load();
        if ((corruption == CopyCorruption::None) ||
            (header.kind != static_cast<std::uint32_t>(rd::MessageKind::CallbackCall)) ||
            (header.pointerCopyCount != 1U) ||
            (!gCopyCorruption.compare_exchange_strong(corruption, CopyCorruption::None)))
        {
            return;
        }
        rd::WirePointerCopy& copy = header.pointerCopies[0];
        if (corruption == CopyCorruption::OutsideTheData)
        {
            copy.stackOffset = header.regionA.top;
        }
        else
        {
            copy.byteCount -= 1U;
        }
    }
} // namespace

TEST(RpcMetadata, CallbackDescriptorOfAnUnknownTypeOrAnotherConnectionFails)
{
    const MetadataServer server{"mddescriptor"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const OnMeta registered = client.registerCallback<OnMeta>("OnMeta", [](rpc::CallbackCall&, const MetaToken token)
                                                              { return token.value; });
    const auto fire = client.get<FireMeta>("fireMeta");
    EXPECT_EQ(fire(registered, MetaToken{4}), 4);
    const mpcabi::test::ClientHolder other{mpcabi::test::connectClient(server.endpoint)};
    rd::Connection& connection = rd::asConnection(*other);
    expectFailure(
        thrownBy(
            [&connection]
            {
                static_cast<void>(callWithValues<FireMeta>(
                    connection, "fireMeta", rd::CallbackArgument{rd::callbackTypeId("OnUnknown"), 1U}, MetaToken{1}));
            }),
        ThrewRemoteError, LastErrorCode::Remote, {"type id", "\"OnMeta\""}, "a callback of an unknown type id");
    // The first registration of `client` has object id 1, but it belongs to another connection.
    expectFailure(
        thrownBy(
            [&connection]
            {
                static_cast<void>(callWithValues<FireMeta>(
                    connection, "fireMeta", rd::CallbackArgument{rd::callbackTypeId("OnMeta"), 1U}, MetaToken{1}));
            }),
        ThrewRemoteError, LastErrorCode::Remote, {"object id 1", "this connection"},
        "the object id of another connection");
    EXPECT_EQ(fire(registered, MetaToken{5}), 5);
    mpcabi::clearLastError();
}

TEST(RpcMetadata, PointerCopyOutsideTheDataOrWithoutTerminatorIsRefused)
{
    const MetadataServer server{"mdcopy"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const OnText callback =
        client.registerCallback<OnText>("OnText",
                                        [](rpc::CallbackCall& call, const char* const text, TextTag)
                                        {
                                            const char* copy = nullptr;
                                            // A null text gives a null copy.
                                            const bool copied = call.tryCopyCString(text, copy) && (copy != nullptr);
                                            return copied ? static_cast<std::int32_t>(std::strlen(copy)) : -1;
                                        });
    const auto fire = client.get<std::int32_t (*)(OnText)>("fireText");
    EXPECT_EQ(fire(callback), 5);
    {
        const mpcabi::test::ScopedTestHook<rd::TestHooks::MessageWritten> hook{rd::TestHooks::messageWritten,
                                                                               &corruptNextCopy};
        for (const CopyCorruption corruption : {CopyCorruption::OutsideTheData, CopyCorruption::NoTerminator})
        {
            gCopyCorruption.store(corruption);
            EXPECT_EQ(fire(callback), -1);
            EXPECT_TRUE(gCopyCorruption.load() == CopyCorruption::None);
        }
    }
    EXPECT_EQ(fire(callback), 5);
}

TEST(RpcMetadata, ReleaseEntryOfAnotherConnectionOrOutOfRangeIsIgnored)
{
    std::mutex mutex;
    std::vector<std::pair<rpc::ConnectionId, rpc::ReleasedCallback>> reported;
    rpc::ServerOptions options{};
    options.onCallbackReleased =
        [&mutex, &reported](const rpc::ConnectionId connection, const rpc::ReleasedCallback& released)
    {
        const std::lock_guard<std::mutex> lock{mutex};
        reported.emplace_back(connection, released);
    };
    const MetadataServer server{"mdrelease", options};
    rpc::Client first = rpc::connect(server.endpoint.c_str());
    rpc::Client second = rpc::connect(server.endpoint.c_str());
    const auto echo = [](rpc::CallbackCall&, const ReleaseToken token) { return token.value; };
    // Object 1 of the first client takes stub entry 0, then objects 1 and 2 of the second take entries 1 and 2.
    const OnRelease kept = first.registerCallback<OnRelease>("OnRelease", echo);
    first.get<void (*)(OnRelease)>("keepRelease")(kept);
    std::shared_ptr<rd::Connection> secondConnection;
    const OnRelease own =
        second.registerCallback<OnRelease>("OnRelease",
                                           [&secondConnection](rpc::CallbackCall&, const ReleaseToken token)
                                           {
                                               secondConnection = rd::currentDispatchConnection()->shared_from_this();
                                               return token.value;
                                           });
    const OnRelease spare = second.registerCallback<OnRelease>("OnRelease", echo);
    const auto fire = second.get<std::int32_t (*)(OnRelease, ReleaseToken)>("fireRelease");
    EXPECT_EQ(fire(own, ReleaseToken{3}), 3);
    EXPECT_TRUE(secondConnection != nullptr);
    auto& posting = static_cast<rd::ClientConnection&>(*secondConnection);
    const std::uint64_t typeId = rd::callbackTypeId("OnRelease");
    // Each names `own` but in one field: the first connection's entry, an entry out of range, another object, an
    // unknown type id and an unknown kind.
    rd::postRelease(posting, rd::ReleaseEntry{rd::ReleaseCallbackKind, 0U, typeId, 0U, 1U});
    rd::postRelease(posting, rd::ReleaseEntry{rd::ReleaseCallbackKind, 0U, typeId, rpc::MaxCallbackSlotCount, 1U});
    rd::postRelease(posting, rd::ReleaseEntry{rd::ReleaseCallbackKind, 0U, typeId, 1U, 9U});
    rd::postRelease(posting, rd::ReleaseEntry{rd::ReleaseCallbackKind, 0U, rd::callbackTypeId("OnUnknown"), 1U, 1U});
    rd::postRelease(posting, rd::ReleaseEntry{rd::ReleaseCallbackKind + 1U, 0U, typeId, 1U, 1U});
    // Posted after them on the same ring, so the server took them first.
    second.unregisterCallback(spare);
    mpcabi::test::expectWithin(
        [&mutex, &reported]
        {
            const std::lock_guard<std::mutex> lock{mutex};
            return !reported.empty();
        },
        std::chrono::seconds{5}, "onCallbackReleased");
    const rpc::ConnectionId secondId = second.get<rpc::ConnectionId (*)()>("connectionOfCall")();
    {
        const std::lock_guard<std::mutex> lock{mutex};
        ASSERT_EQ(reported.size(), 1U);
        EXPECT_EQ(reported[0].first, secondId);
        EXPECT_TRUE(reported[0].second.is(spare));
    }
    EXPECT_EQ(server.server.stats().stubEntries, 2U);
    // Both other registrations are intact.
    EXPECT_EQ(fire(own, ReleaseToken{4}), 4);
    std::int32_t result = 0;
    {
        // A thread of the server still reaches the handler of the first client.
        mpcabi::test::ThreadGroup group;
        group.spawn([&result] { result = gKeptRelease.load()(ReleaseToken{6}); });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(result, 6);
}

TEST(RpcMetadata, RegistrationNameWithoutTerminatorIsMalformed)
{
    const MetadataServer server{"mdname"};
    const mpcabi::test::ClientHolder client{mpcabi::test::connectClient(server.endpoint)};
    rd::Connection& connection = rd::asConnection(*client);
    const char name[] = "OnName";
    // The bound of the name ends before its terminator.
    EXPECT_EQ(static_cast<std::uint32_t>(registerByHand(connection, name, std::strlen(name), 1U).status),
              static_cast<std::uint32_t>(rd::RegistrationStatus::Malformed));
    EXPECT_EQ(server.server.stats().stubEntries, 0U);
    // The same request with the terminator in the bound registers.
    EXPECT_EQ(static_cast<std::uint32_t>(registerByHand(connection, name, sizeof name, 1U).status),
              static_cast<std::uint32_t>(rd::RegistrationStatus::Registered));
    EXPECT_EQ(server.server.stats().stubEntries, 1U);
}
