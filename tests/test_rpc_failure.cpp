// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Failed calls through noexcept function pointers: the FailureValue of the result and the out-parameters, the stand-in
// of Client::get() and getManual(), and the FailureValue of a server's callback stub.

#include "support/transport_harness.hpp"

#include <cstdint>
#include <gtest/gtest.h>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <stdexcept>
#include <string>

namespace
{
    namespace rpc = mpcabi::rpc;
    using mpcabi::LastErrorCode;
    using mpcabi::test::expectFailure;
    using mpcabi::test::ThrewRpcError;
    using mpcabi::test::thrownBy;

    enum class Status : std::int32_t
    {
        Ok = 0,
        Closed = 1,
        Failed = 2,
        FromPolicy = 3,
        FromStandIn = 4
    };

    /// A session of a C API, which its functions return or write through a Session** parameter.
    struct Session final
    {
        std::int32_t id;
    };

    Session gDeadSession{-1};

    /// The parameter of the signature whose CallbackPolicy returns Status::FromPolicy.
    struct PolicyToken final
    {
        std::int32_t value;
    };

    using PolicySignature = Status (*)(PolicyToken, Status*) noexcept;

    /// The value of twice(), a type of this file: CallbackPolicy specializations of other files never reach its
    /// signatures.
    struct Amount final
    {
        std::int32_t value;
    };

    /// The callback type of the stub test, whose handler throws.
    using OnProbe = Status (*)(std::int32_t, Status*);

    /// What fireProbe() saw: the stub's result and out-parameter.
    struct StubOutcome final
    {
        Status result;
        Status detail;
    };
} // namespace

namespace mpcabi::rpc
{
    template <>
    struct FailureValue<Status>
    {
        static Status onFailure(const LastErrorCode code) noexcept
        {
            return (code == LastErrorCode::Closed) ? Status::Closed : Status::Failed;
        }
    };

    template <>
    struct FailureValue<Session*>
    {
        static Session* onFailure(LastErrorCode /*code*/) noexcept
        {
            return &gDeadSession;
        }
    };

    template <>
    struct CallbackPolicy<PolicySignature>
    {
        static Status onFailure(LastErrorCode /*code*/, const char* /*message*/) noexcept
        {
            return Status::FromPolicy;
        }
    };
} // namespace mpcabi::rpc

namespace
{
    Status check(const std::int32_t value, Status* /*detail*/)
    {
        return (value >= 0) ? Status::Ok : Status::Failed;
    }

    Amount twice(const Amount amount)
    {
        return Amount{amount.value * 2};
    }

    StubOutcome fireProbe(const OnProbe probe)
    {
        Status detail = Status::Ok;
        const Status result = probe(5, &detail);
        return StubOutcome{result, detail};
    }

    /// A Server of the functions above on a new endpoint whose name starts with `prefix`.
    struct FailureServer final
    {
        explicit FailureServer(const char* const prefix)
            : endpoint{mpcabi::test::uniqueEndpoint(prefix)}, server{endpoint.c_str(), functions(), options()}
        {
        }

        static rpc::FunctionCollection functions()
        {
            rpc::FunctionCollection result;
            result.bind("check", &check);
            result.bind("twice", &twice);
            result.bind("fireProbe", &fireProbe);
            return result;
        }

        static rpc::ServerOptions options()
        {
            rpc::ServerOptions result{};
            result.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnProbe, 1U>{"OnProbe"}};
            return result;
        }

        std::string endpoint;
        rpc::Server server;
    };

    /// What the stand-ins of the tests saw.
    struct StandInLog final
    {
        int calls = 0;
        std::int32_t value = 0;
        LastErrorCode code = LastErrorCode::None;
    };

    StandInLog gStandIn{};

    Status standIn(const std::int32_t value, Status* const detail) noexcept
    {
        ++gStandIn.calls;
        gStandIn.value = value;
        gStandIn.code = mpcabi::lastErrorCode();
        if (detail != nullptr)
        {
            *detail = Status::FromStandIn;
        }
        return Status::FromStandIn;
    }

    Status otherStandIn(std::int32_t /*value*/, Status* /*detail*/) noexcept
    {
        return Status::Failed;
    }

    Amount countingStandIn(Amount /*amount*/) noexcept
    {
        ++gStandIn.calls;
        return Amount{-1};
    }

    using Check = Status (*)(std::int32_t, Status*) noexcept;
} // namespace

TEST(RpcFailure, FailureValueReachesTheResultAndEveryNonNullOutParameter)
{
    const FailureServer server{"rfvalue"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto twoOut = client.get<Status (*)(Status*, std::int32_t, Status*) noexcept>("missing");
    Status first = Status::Ok;
    Status second = Status::Ok;
    EXPECT_TRUE(twoOut(&first, 1, &second) == Status::Failed);
    EXPECT_TRUE(first == Status::Failed);
    EXPECT_TRUE(second == Status::Failed);
    EXPECT_TRUE(mpcabi::lastErrorCode() == LastErrorCode::InvalidName);
    // onFailure() gets the code: Closed once the Client is closed.
    const auto check = client.get<Check>("check");
    client.close();
    EXPECT_TRUE(check(1, nullptr) == Status::Closed);
    EXPECT_TRUE(twoOut(nullptr, 1, &second) == Status::Closed);
    EXPECT_TRUE(second == Status::Closed);
    mpcabi::clearLastError();
}

TEST(RpcFailure, FailureValueLeavesOtherParametersAlone)
{
    const FailureServer server{"rfothers"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto function = client.get<std::int32_t (*)(const Status*, std::int32_t*) noexcept>("missing");
    Status input = Status::Ok;
    std::int32_t output = 7;
    EXPECT_EQ(function(&input, &output), 0);
    EXPECT_TRUE(input == Status::Ok);
    EXPECT_EQ(output, 7);
    mpcabi::clearLastError();
}

TEST(RpcFailure, FailureValueOfAPointerType)
{
    const FailureServer server{"rfpointer"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto current = client.get<Session* (*)() noexcept>("missing");
    const auto open = client.get<std::int32_t (*)(Session**) noexcept>("missing");
    Session live{4};
    Session* session = &live;
    EXPECT_TRUE(current() == &gDeadSession);
    EXPECT_EQ(open(&session), 0);
    EXPECT_TRUE(session == &gDeadSession);
    mpcabi::clearLastError();
}

TEST(RpcFailure, CallbackPolicyOfThePointerTypeWinsForTheResult)
{
    const FailureServer server{"rfpolicy"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto function = client.get<PolicySignature>("missing");
    Status detail = Status::Ok;
    EXPECT_TRUE(function(PolicyToken{1}, &detail) == Status::FromPolicy);
    EXPECT_TRUE(detail == Status::Failed);
    mpcabi::clearLastError();
}

TEST(RpcFailure, StandInTakesOverTheFailedCall)
{
    const FailureServer server{"rfstandin"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const Check check = client.get<Check>("check", &standIn);
    gStandIn = StandInLog{};
    Status detail = Status::Ok;
    EXPECT_TRUE(check(3, &detail) == Status::Ok);
    EXPECT_EQ(gStandIn.calls, 0);
    // The stand-in gets the arguments and the recorded failure, and the FailureValue writes nothing.
    const Check missing = client.get<Check>("missing", &standIn);
    EXPECT_TRUE(missing(9, &detail) == Status::FromStandIn);
    EXPECT_TRUE(detail == Status::FromStandIn);
    EXPECT_EQ(gStandIn.calls, 1);
    EXPECT_EQ(gStandIn.value, 9);
    EXPECT_TRUE(gStandIn.code == LastErrorCode::InvalidName);
    // A closed binding keeps its stand-in.
    client.close();
    EXPECT_TRUE(check(4, nullptr) == Status::FromStandIn);
    EXPECT_TRUE(gStandIn.code == LastErrorCode::Closed);
    mpcabi::clearLastError();
}

TEST(RpcFailure, LambdaStandIn)
{
    const FailureServer server{"rflambda"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto doubled = client.get<Amount (*)(Amount) noexcept>("twice", [](const Amount amount) noexcept
                                                                 { return Amount{-amount.value}; });
    EXPECT_EQ(doubled(Amount{3}).value, 6);
    client.close();
    EXPECT_EQ(doubled(Amount{3}).value, -3);
    mpcabi::clearLastError();
}

TEST(RpcFailure, SameNameNeedsTheSameStandIn)
{
    const FailureServer server{"rfsame"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const Check first = client.get<Check>("check", &standIn);
    EXPECT_TRUE(client.get<Check>("check", &standIn) == first);
    expectFailure(thrownBy([&client] { static_cast<void>(client.get<Check>("check", &otherStandIn)); }), ThrewRpcError,
                  LastErrorCode::InvalidArgument, {"\"check\"", "stand-in"}, "another stand-in");
    expectFailure(thrownBy([&client] { static_cast<void>(client.get<Check>("check")); }), ThrewRpcError,
                  LastErrorCode::InvalidArgument, {"\"check\""}, "no stand-in after one");
    const Check plain = client.get<Check>("missing");
    expectFailure(thrownBy([&client] { static_cast<void>(client.get<Check>("missing", &standIn)); }), ThrewRpcError,
                  LastErrorCode::InvalidArgument, {"\"missing\""}, "a stand-in after none");
    EXPECT_TRUE(client.get<Check>("missing", nullptr) == plain);
    // Another Client binds the name on its own.
    rpc::Client other = rpc::connect(server.endpoint.c_str());
    EXPECT_TRUE(other.get<Check>("check", &otherStandIn) != first);
    mpcabi::clearLastError();
}

TEST(RpcFailure, ManualFunctionTakesAStandIn)
{
    const FailureServer server{"rfmanual"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto encoder = [](rpc::ManualCall<Amount>& call, const Amount amount) { return call.invoke(amount); };
    using Twice = Amount (*)(Amount) noexcept;
    const auto withStandIn = client.getManual<Twice>("twice", encoder, &countingStandIn);
    const auto withoutStandIn = client.getManual<Twice>("twice", encoder);
    gStandIn = StandInLog{};
    EXPECT_EQ(withStandIn(Amount{4}).value, 8);
    client.close();
    EXPECT_EQ(withStandIn(Amount{4}).value, -1);
    EXPECT_EQ(gStandIn.calls, 1);
    EXPECT_EQ(withoutStandIn(Amount{4}).value, 0);
    EXPECT_TRUE(mpcabi::lastErrorCode() == LastErrorCode::Closed);
    mpcabi::clearLastError();
}

TEST(RpcFailure, StubWritesTheFailureValue)
{
    const FailureServer server{"rfstub"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const OnProbe probe = client.registerCallback<OnProbe>(
        "OnProbe", [](rpc::CallbackCall&, std::int32_t, Status*) -> Status { throw std::runtime_error{"probe"}; });
    const StubOutcome outcome = client.get<StubOutcome (*)(OnProbe)>("fireProbe")(probe);
    EXPECT_TRUE(outcome.result == Status::Failed);
    EXPECT_TRUE(outcome.detail == Status::Failed);
}
