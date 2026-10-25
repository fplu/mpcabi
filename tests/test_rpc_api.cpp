// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The rpc API on function calls: the trampolines of Client::get(), the error contract,
// callback stubs included, signature fingerprints, connection hooks and ids, the counters, manual
// calls, FunctionCollection, TypeRegistration and the traits layer.

#include "support/transport_harness.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <iostream>
#include <list>
#include <mpcabi/c_api/status.h>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace
{
    /// A sample of the Probe signature, whose CallbackPolicy returns -1.
    struct Sample final
    {
        std::int32_t value;
    };

    using Probe = std::int32_t (*)(Sample) noexcept;

    /// Elements that a server function doubles in place; the caller's copy follows through a copy-back.
    struct Doubled final
    {
        std::int32_t* values;
        std::size_t count;
    };

    /// Both have an init hook that declares the callback type name "OnReading", for different callback types.
    struct Gauge final
    {
        std::int32_t reading;
    };

    struct Meter final
    {
        double reading;
    };

    /// Parameters of callback types private to one test each.
    struct FailingToken final
    {
        std::int32_t value;
    };

    struct ServerSideToken final
    {
        std::int32_t value;
    };

    struct ClientSideToken final
    {
        std::int64_t value;
    };

    struct PointerTag final
    {
        std::int32_t value;
    };

    struct NestedToken final
    {
        std::int32_t value;
    };

    using OnFailing = std::int32_t (*)(FailingToken);
    using OnServerSide = void (*)(ServerSideToken);
    using OnClientSide = void (*)(ClientSideToken);
    using OnPointer = void (*)(const std::int32_t*, PointerTag);
    using OnNested = std::int32_t (*)(NestedToken);
} // namespace

namespace mpcabi::rpc
{
    template <>
    struct CallbackPolicy<Probe>
    {
        static std::int32_t onFailure(LastErrorCode /*code*/, const char* /*message*/) noexcept
        {
            return -1;
        }
    };

    template <>
    struct CallbackPolicy<OnFailing>
    {
        static std::int32_t onFailure(LastErrorCode /*code*/, const char* /*message*/) noexcept
        {
            return -3;
        }
    };

    template <>
    struct IpcTypeTraits<Doubled>
    {
        static constexpr TransferKind Kind = TransferKind::Custom;

        struct Adapter final
        {
            static void writeArgument(CallWriter& writer, const Doubled& value)
            {
                const RemoteStackAddress<std::int32_t> address = writer.pushArray(value.values, value.count);
                writer.copyBackOnReturn(value.values, address);
                writer.write(address);
            }

            static Doubled readArgument(CallReader& reader)
            {
                const auto address = reader.read<RemoteStackAddress<std::int32_t>>();
                return Doubled{reader.pointer(address), address.count()};
            }
        };
    };

    template <>
    struct IpcTypeTraits<Gauge>
    {
        // Neither type travels, so nothing reads it.
        [[maybe_unused]] static constexpr TransferKind Kind = TransferKind::Value;

        static void init(TypeRegistration& types)
        {
            types.registerCallbackType<void (*)(std::int32_t)>("OnReading");
        }
    };

    template <>
    struct IpcTypeTraits<Meter>
    {
        // Neither type travels, so nothing reads it.
        [[maybe_unused]] static constexpr TransferKind Kind = TransferKind::Value;

        static void init(TypeRegistration& types)
        {
            types.registerCallbackType<void (*)(double)>("OnReading");
        }
    };
} // namespace mpcabi::rpc

namespace
{
    namespace rpc = mpcabi::rpc;
    using Clock = std::chrono::steady_clock;
    using mpcabi::LastErrorCode;
    using mpcabi::test::expectFailure;
    using mpcabi::test::ThrewRemoteError;
    using mpcabi::test::ThrewRpcError;
    using mpcabi::test::ThrewTransportError;
    using mpcabi::test::thrownBy;
    using mpcabi::test::uniqueEndpoint;

    using Binary = std::int32_t (*)(std::int32_t, std::int32_t);
    using QuietBinary = std::int32_t (*)(std::int32_t, std::int32_t) noexcept;
    using Which = std::int32_t (*)();

    std::int32_t add(const std::int32_t left, const std::int32_t right)
    {
        return left + right;
    }

    std::int32_t sub(const std::int32_t left, const std::int32_t right)
    {
        return left - right;
    }

    std::int32_t addQuietly(const std::int32_t left, const std::int32_t right) noexcept
    {
        return left + right;
    }

    std::int32_t throwing(std::int32_t /*left*/, std::int32_t /*right*/)
    {
        throw std::runtime_error{"boom from throwing"};
    }

    float scale(const float value, const float factor)
    {
        return value * factor;
    }

    std::int32_t probe(const Sample sample) noexcept
    {
        return sample.value;
    }

    void doubleAll(const Doubled doubled)
    {
        for (std::size_t index = 0U; index < doubled.count; ++index)
        {
            doubled.values[index] *= 2;
        }
    }

    std::int32_t one()
    {
        return 1;
    }

    std::int32_t two()
    {
        return 2;
    }

    rpc::FunctionCollection arithmetic()
    {
        rpc::FunctionCollection functions;
        functions.bind("add", &add);
        functions.bind("sub", &sub);
        functions.bind("addQuietly", &addQuietly);
        functions.bind("throwing", &throwing);
        functions.bind("scale", &scale);
        functions.bind("probe", &probe);
        functions.bind("doubleAll", &doubleAll);
        return functions;
    }

    /// A Server of arithmetic() on a new endpoint whose name starts with `prefix`.
    struct ArithmeticServer final
    {
        explicit ArithmeticServer(const char* const prefix, const rpc::ServerOptions& options = {})
            : endpoint{uniqueEndpoint(prefix)}, server{endpoint.c_str(), arithmetic(), options}
        {
        }

        std::string endpoint;
        rpc::Server server;
    };

    int codeOf(const LastErrorCode code) noexcept
    {
        return static_cast<int>(code);
    }

    /// Fails the test, naming `what`, unless a noexcept call returned `expected` and left the last error `code`.
    void expectPolicy(const std::int32_t result, const std::int32_t expected, const LastErrorCode code,
                      const std::string& what)
    {
        if ((result != expected) || (mpcabi::lastErrorCode() != code))
        {
            throw std::runtime_error{what + ": returned " + std::to_string(result) + " with last error " +
                                     std::to_string(codeOf(mpcabi::lastErrorCode())) + " \"" +
                                     mpcabi::lastErrorMessage() + "\""};
        }
    }

    /// A signature that only the pool test uses, so it alone takes the trampolines.
    struct PoolToken final
    {
        std::int32_t value;
    };

    using PoolFunction = std::int32_t (*)(PoolToken);
    using QuietPoolFunction = std::int32_t (*)(PoolToken) noexcept;

    std::int32_t echo(const PoolToken token)
    {
        return token.value;
    }

    /// The types of the functions below, spelled with decltype(), keep the const of their pointer parameter on MSVC.
    struct Spelling final
    {
        std::int32_t value;
    };

    std::int32_t isNull(const Spelling* const spelling)
    {
        return (spelling == nullptr) ? 1 : 0;
    }

    /// The local function paired with the stub of OnSpelling; it never runs.
    std::int32_t onSpelling(const Spelling* const spelling)
    {
        return (spelling == nullptr) ? -1 : -2;
    }

    using OnSpelling = decltype(&onSpelling);

    std::int32_t fireSpelling(const OnSpelling callback)
    {
        return callback(nullptr);
    }
} // namespace

TEST(RpcTrampolines, NamesOfOneSignatureGetPointersOfTheirOwn)
{
    const ArithmeticServer server{"tpnames"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const Binary remoteAdd = client.get<Binary>("add");
    const Binary remoteSub = client.get<Binary>("sub");
    EXPECT_TRUE(remoteAdd != remoteSub);
    EXPECT_EQ(remoteAdd(7, 5), 12);
    EXPECT_EQ(remoteSub(7, 5), 2);
    EXPECT_TRUE(client.get<Binary>("add") == remoteAdd);
    EXPECT_EQ(client.stats().boundTrampolines, 2U);
}

TEST(RpcTrampolines, OneNameFromFourThreadsAtOnceGivesOnePointer)
{
    const ArithmeticServer server{"tpthreads"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    std::array<Binary, 4U> pointers{};
    {
        mpcabi::test::ThreadGroup group;
        mpcabi::test::StartBarrier barrier{pointers.size()};
        for (std::size_t index = 0U; index < pointers.size(); ++index)
        {
            group.spawn(
                [&client, &barrier, &pointers, index]
                {
                    barrier.arriveAndWait();
                    pointers[index] = client.get<Binary>("add");
                });
        }
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    for (const Binary pointer : pointers)
    {
        EXPECT_TRUE(pointer == pointers[0]);
    }
    EXPECT_TRUE(client.get<Binary>("add") == pointers[0]);
    EXPECT_EQ(pointers[0](2, 3), 5);
    EXPECT_EQ(client.stats().boundTrampolines, 1U);
}

TEST(RpcTrampolines, TwoClientsGetPointersToTheirOwnConnection)
{
    const std::string firstEndpoint = uniqueEndpoint("tpfirst");
    const std::string secondEndpoint = uniqueEndpoint("tpsecond");
    rpc::FunctionCollection firstFunctions;
    firstFunctions.bind("which", &one);
    rpc::FunctionCollection secondFunctions;
    secondFunctions.bind("which", &two);
    const rpc::Server firstServer{firstEndpoint.c_str(), firstFunctions};
    const rpc::Server secondServer{secondEndpoint.c_str(), secondFunctions};
    rpc::Client first = rpc::connect(firstEndpoint.c_str());
    rpc::Client second = rpc::connect(secondEndpoint.c_str());
    const Which fromFirst = first.get<Which>("which");
    const Which fromSecond = second.get<Which>("which");
    EXPECT_TRUE(fromFirst != fromSecond);
    EXPECT_EQ(fromFirst(), 1);
    EXPECT_EQ(fromSecond(), 2);
    first.close();
    expectFailure(thrownBy([fromFirst] { static_cast<void>(fromFirst()); }), ThrewTransportError, LastErrorCode::Closed,
                  {"closed"}, "a pointer of the closed Client");
    EXPECT_EQ(fromSecond(), 2);
    mpcabi::clearLastError();
}

TEST(RpcTrampolines, FailedGetLeavesOtherPointersWorking)
{
    const ArithmeticServer server{"tpfailed"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const Binary remoteAdd = client.get<Binary>("add");
    expectFailure(thrownBy([&client] { static_cast<void>(client.get<Binary>(nullptr)); }), ThrewRpcError,
                  LastErrorCode::InvalidName, {"null"}, "get() of a null name");
    const std::string tooLong(rpc::MaxFunctionNameBytes, 'n');
    expectFailure(thrownBy([&client, &tooLong] { static_cast<void>(client.get<Binary>(tooLong.c_str())); }),
                  ThrewRpcError, LastErrorCode::InvalidName, {"MPCABI_MAX_FUNCTION_NAME_BYTES"},
                  "get() of a name that does not fit");
    EXPECT_EQ(remoteAdd(1, 2), 3);
    EXPECT_TRUE(client.get<Binary>("add") == remoteAdd);
    EXPECT_EQ(client.stats().boundTrampolines, 1U);
    mpcabi::clearLastError();
}

TEST(RpcTrampolines, PoolOfASignatureFillsUpAndReusesTheSlotFreedFirst)
{
    // bind() and get() scan their tables, so above 4096 names the test binds 4096 and leaves exhaustion out.
    constexpr std::size_t count = (rpc::MaxFunctionCount <= 4096U) ? rpc::MaxFunctionCount : 4096U;
    constexpr bool full = count == rpc::MaxFunctionCount;
    std::vector<std::string> names;
    rpc::FunctionCollection functions;
    for (std::size_t index = 0U; index < count; ++index)
    {
        names.push_back("echo" + std::to_string(index));
        functions.bind(names.back().c_str(), &echo);
    }
    if constexpr (full)
    {
        expectFailure(thrownBy([&functions] { functions.bind("echoMore", &echo); }), ThrewRpcError,
                      LastErrorCode::Exhausted, {"echoMore", "MPCABI_MAX_FUNCTION_COUNT"}, "a bind beyond the table");
    }
    const std::string endpoint = uniqueEndpoint("tppool");
    const rpc::Server server{endpoint.c_str(), functions};

    rpc::Client first = rpc::connect(endpoint.c_str());
    std::vector<PoolFunction> pointers;
    pointers.reserve(names.size());
    for (const std::string& name : names)
    {
        pointers.push_back(first.get<PoolFunction>(name.c_str()));
    }
    // Distinct even where the linker folds identical code (MSVC Release, /OPT:ICF).
    EXPECT_EQ(std::set<PoolFunction>(pointers.begin(), pointers.end()).size(), count);
    for (std::size_t index = 0U; index < count; ++index)
    {
        const auto value = static_cast<std::int32_t>(index);
        EXPECT_EQ(pointers[index](PoolToken{value}), value);
    }
    const QuietPoolFunction quiet = first.get<QuietPoolFunction>(names[0].c_str());
    EXPECT_EQ(quiet(PoolToken{7}), 7);

    rpc::Client second = rpc::connect(endpoint.c_str());
    if constexpr (full)
    {
        expectFailure(thrownBy([&second, &names] { static_cast<void>(second.get<PoolFunction>(names[0].c_str())); }),
                      ThrewRpcError, LastErrorCode::Exhausted, {names[0], "MPCABI_MAX_FUNCTION_COUNT"},
                      "a get() beyond the pool");
    }
    else
    {
        std::cout << "MPCABI_MAX_FUNCTION_COUNT is above 4096: the pool was not filled\n";
    }

    first.close();
    EXPECT_EQ(first.stats().boundTrampolines, 0U);
    expectFailure(thrownBy([&pointers] { static_cast<void>(pointers[0](PoolToken{1})); }), ThrewTransportError,
                  LastErrorCode::Closed, {}, "a kept pointer of the closed Client");
    mpcabi::clearLastError();
    expectPolicy(quiet(PoolToken{1}), 0, LastErrorCode::Closed, "a kept noexcept pointer of the closed Client");
    mpcabi::clearLastError();
    if constexpr (full)
    {
        // The slots of `first` went back in index order: the one freed first is reused first, and a pointer kept
        // from `first` now calls the binding of `second`.
        EXPECT_TRUE(second.get<PoolFunction>(names[1].c_str()) == pointers[0]);
        EXPECT_EQ(pointers[0](PoolToken{5}), 5);
    }
}

TEST(RpcTrampolines, EverySpellingOfASignatureReachesItsBindings)
{
    const std::string endpoint = uniqueEndpoint("tpspelling");
    rpc::FunctionCollection functions;
    functions.bind("isNull", &isNull);
    functions.bind("fireSpelling", &fireSpelling);
    rpc::ServerOptions options{};
    options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnSpelling, 1U>{"OnSpelling"}};
    const rpc::Server server{endpoint.c_str(), functions, options};
    rpc::Client client = rpc::connect(endpoint.c_str());
    const auto spelled = client.get<decltype(&isNull)>("isNull");
    EXPECT_EQ(spelled(nullptr), 1);
    EXPECT_TRUE(client.get<std::int32_t (*)(const Spelling*)>("isNull") == spelled);
    static_cast<void>(client.registerCallback<OnSpelling>(
        "OnSpelling", &onSpelling, [](rpc::CallbackCall&, const Spelling*) -> std::int32_t { return 2; }));
    EXPECT_EQ(client.get<decltype(&fireSpelling)>("fireSpelling")(&onSpelling), 2);
}

TEST(RpcErrors, StoppedServerFailsCallsWithClosed)
{
    ArithmeticServer server{"erstopped"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const Binary loud = client.get<Binary>("add");
    const QuietBinary quiet = client.get<QuietBinary>("add");
    EXPECT_EQ(loud(1, 1), 2);
    server.server.requestStop();
    server.server.run();
    expectFailure(thrownBy([loud] { static_cast<void>(loud(1, 1)); }), ThrewTransportError, LastErrorCode::Closed, {},
                  "a call after the server stopped");
    mpcabi::clearLastError();
    expectPolicy(quiet(1, 1), 0, LastErrorCode::Closed, "a noexcept call after the server stopped");
    mpcabi::clearLastError();
}

TEST(RpcErrors, LocalCloseFailsCallsWithClosed)
{
    const ArithmeticServer server{"erclosed"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const Binary loud = client.get<Binary>("add");
    const QuietBinary quiet = client.get<QuietBinary>("add");
    EXPECT_EQ(quiet(1, 1), 2);
    client.close();
    EXPECT_FALSE(client.isOpen());
    expectFailure(thrownBy([loud] { static_cast<void>(loud(1, 1)); }), ThrewTransportError, LastErrorCode::Closed, {},
                  "a call after close()");
    mpcabi::clearLastError();
    expectPolicy(quiet(1, 1), 0, LastErrorCode::Closed, "a noexcept call after close()");
    expectFailure(thrownBy([&client] { static_cast<void>(client.get<Binary>("add")); }), ThrewTransportError,
                  LastErrorCode::Closed, {"add", "closed"}, "get() after close()");
    mpcabi::clearLastError();
}

TEST(RpcErrors, RemoteThrowCarriesItsText)
{
    const ArithmeticServer server{"erremote"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const Binary loud = client.get<Binary>("throwing");
    expectFailure(thrownBy([loud] { static_cast<void>(loud(1, 1)); }), ThrewRemoteError, LastErrorCode::Remote,
                  {"call of throwing", "boom from throwing"}, "a function that throws");
    mpcabi::clearLastError();
    expectPolicy(client.get<QuietBinary>("throwing")(1, 1), 0, LastErrorCode::Remote, "a noexcept call that throws");
    EXPECT_TRUE(std::strstr(mpcabi::lastErrorMessage(), "boom from throwing") != nullptr);
    mpcabi::clearLastError();
}

TEST(RpcErrors, UnboundNameFailsWithInvalidName)
{
    const ArithmeticServer server{"erunbound"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const Binary loud = client.get<Binary>("missing");
    expectFailure(thrownBy([loud] { static_cast<void>(loud(1, 1)); }), ThrewRpcError, LastErrorCode::InvalidName,
                  {"call of missing", "no function of this name is bound"}, "a name the server does not bind");
    mpcabi::clearLastError();
    expectPolicy(client.get<QuietBinary>("missing")(1, 1), 0, LastErrorCode::InvalidName,
                 "a noexcept call of a name the server does not bind");
    mpcabi::clearLastError();
}

TEST(RpcErrors, SignatureMismatchFailsWithProtocolMismatch)
{
    const ArithmeticServer server{"ermismatch"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    expectFailure(thrownBy([&client] { static_cast<void>(client.get<Binary>("scale")(1, 1)); }), ThrewRpcError,
                  LastErrorCode::ProtocolMismatch, {"scale"}, "a call whose signature differs");
    mpcabi::clearLastError();
    expectPolicy(client.get<QuietBinary>("scale")(1, 1), 0, LastErrorCode::ProtocolMismatch,
                 "a noexcept call whose signature differs");
    mpcabi::clearLastError();
}

TEST(RpcErrors, LinkLimitFailsASecondThreadWithExhausted)
{
    rpc::ServerOptions options{};
    options.maxLinksPerConnection = 1U;
    const ArithmeticServer server{"erlinks", options};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const Binary loud = client.get<Binary>("add");
    const QuietBinary quiet = client.get<QuietBinary>("add");
    // This thread holds the only link.
    EXPECT_EQ(loud(1, 1), 2);
    mpcabi::test::Thrown thrown{};
    std::int32_t quietResult = 1;
    LastErrorCode quietCode = LastErrorCode::None;
    {
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [loud, quiet, &thrown, &quietResult, &quietCode]
            {
                thrown = thrownBy([loud] { static_cast<void>(loud(1, 1)); });
                quietResult = quiet(1, 1);
                quietCode = mpcabi::lastErrorCode();
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    expectFailure(thrown, ThrewRpcError, LastErrorCode::Exhausted, {"ServerOptions::maxLinksPerConnection"},
                  "a second thread beyond the link limit");
    EXPECT_EQ(quietResult, 0);
    EXPECT_EQ(codeOf(quietCode), codeOf(LastErrorCode::Exhausted));
    EXPECT_EQ(loud(2, 2), 4);
}

TEST(RpcErrors, LinkSetupTimeoutFailsWithTimeout)
{
    // One link per connection: each first call below needs the request slot of the one before.
    rpc::ServerOptions serverOptions{};
    serverOptions.maxLinksPerConnection = 1U;
    const ArithmeticServer server{"ertimeout", serverOptions};
    rpc::ConnectOptions options{};
    options.handshakeTimeout = std::chrono::milliseconds{200};
    rpc::Client client = rpc::connect(server.endpoint.c_str(), options);
    const Binary loud = client.get<Binary>("add");
    const QuietBinary quiet = client.get<QuietBinary>("add");
    const auto slotFree = [&server] { return server.server.stats().responderThreads == 0U; };
    for (const bool quietCall : {false, true})
    {
        mpcabi::test::expectWithin(slotFree, std::chrono::seconds{5}, "the server ending the link before");
        bool stalled = false;
        {
            // The server's watcher takes the link request up, then stalls in the start of the link's server thread.
            const mpcabi::test::ResponderStall stall;
            if (quietCall)
            {
                expectPolicy(quiet(1, 1), 0, LastErrorCode::Timeout,
                             "a noexcept first call whose link is not set up in time");
                EXPECT_TRUE(std::strstr(mpcabi::lastErrorMessage(), "ConnectOptions::handshakeTimeout") != nullptr);
            }
            else
            {
                expectFailure(thrownBy([loud] { static_cast<void>(loud(1, 1)); }), ThrewTransportError,
                              LastErrorCode::Timeout, {"ConnectOptions::handshakeTimeout"},
                              "a first call whose link is not set up in time");
            }
            stalled = stall.waitStalled();
        }
        EXPECT_TRUE(stalled);
        // Released, the watcher finds the request given up, frees its slot and ends the link's server thread.
        mpcabi::test::expectWithin(slotFree, std::chrono::seconds{5}, "the server dropping the abandoned link");
        mpcabi::clearLastError();
        EXPECT_EQ(loud(2, 2), 4);
        client.releaseCurrentThread();
    }
}

TEST(RpcErrors, ConnectWithoutAServerTimesOut)
{
    rpc::ConnectOptions options{};
    options.handshakeTimeout = std::chrono::milliseconds{100};
    const std::string endpoint = uniqueEndpoint("ernobody");
    const Clock::time_point start = Clock::now();
    expectFailure(thrownBy([&endpoint, &options] { static_cast<void>(rpc::connect(endpoint.c_str(), options)); }),
                  ThrewTransportError, LastErrorCode::Timeout, {}, "a connect without a server");
    EXPECT_TRUE((Clock::now() - start) >= options.handshakeTimeout);
    mpcabi::clearLastError();
}

TEST(RpcErrors, InvalidNamesFailWithInvalidName)
{
    expectFailure(thrownBy([] { static_cast<void>(rpc::connect(nullptr)); }), ThrewRpcError, LastErrorCode::InvalidName,
                  {}, "a connect to a null endpoint");
    expectFailure(thrownBy([] { static_cast<void>(rpc::connect("not an endpoint!")); }), ThrewRpcError,
                  LastErrorCode::InvalidName, {}, "a connect to an invalid endpoint");
    expectFailure(thrownBy([] { const rpc::Server server{"not an endpoint!", arithmetic()}; }), ThrewRpcError,
                  LastErrorCode::InvalidName, {}, "a server on an invalid endpoint");
    mpcabi::clearLastError();
}

TEST(RpcErrors, LastErrorFollowsTheNoexceptFailures)
{
    const ArithmeticServer server{"erlast"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const Probe failing = client.get<Probe>("missing");
    const Probe working = client.get<Probe>("probe");
    mpcabi::clearLastError();
    // CallbackPolicy<Probe> returns -1.
    expectPolicy(failing(Sample{3}), -1, LastErrorCode::InvalidName, "a failing call of a policy signature");
    EXPECT_EQ(static_cast<int>(mpcabi_last_error_code()), static_cast<int>(mpcabi_status_invalid_name));
    EXPECT_TRUE(std::strcmp(mpcabi_last_error_message(), mpcabi::lastErrorMessage()) == 0);
    // A success keeps the last error.
    EXPECT_EQ(working(Sample{4}), 4);
    EXPECT_EQ(codeOf(mpcabi::lastErrorCode()), codeOf(LastErrorCode::InvalidName));
    mpcabi::clearLastError();
    EXPECT_EQ(codeOf(mpcabi::lastErrorCode()), codeOf(LastErrorCode::None));
    EXPECT_EQ(static_cast<int>(mpcabi_last_error_code()), static_cast<int>(mpcabi_status_ok));
}

TEST(RpcFingerprints, IntAgainstFloatNamesTheFunction)
{
    const ArithmeticServer server{"fpmismatch"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto asFloats = client.get<float (*)(float, float)>("scale");
    EXPECT_TRUE(asFloats(1.5F, 2.0F) == 3.0F);
    expectFailure(thrownBy([&client] { static_cast<void>(client.get<Binary>("scale")(3, 2)); }), ThrewRpcError,
                  LastErrorCode::ProtocolMismatch, {"call of scale", "function scale", "fingerprint"},
                  "int(*)(int, int) against float(*)(float, float)");
    mpcabi::clearLastError();
}

TEST(RpcFingerprints, NoexceptMatchesEitherWay)
{
    const ArithmeticServer server{"fpnoexcept"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    EXPECT_EQ(client.get<Binary>("addQuietly")(2, 3), 5);
    EXPECT_EQ(client.get<QuietBinary>("add")(4, 5), 9);
}

namespace
{
    /// Calls of hold() in progress.
    std::atomic<int> gHeldCalls{0};

    /// Where hold() waits.
    mpcabi::test::Gate gHoldGate;

    /// What the hooks of a connection test's Server saw. Its server functions read it, so it is global.
    class HookLog final
    {
      public:
        void clear()
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            connects_.clear();
            disconnects_.clear();
            heldAtDisconnect_ = 0;
            listsEmpty_ = true;
        }

        /// ServerOptions whose hooks record into this log.
        rpc::ServerOptions options()
        {
            rpc::ServerOptions result{};
            result.onConnect = [this](const rpc::ConnectionId connection)
            {
                const std::lock_guard<std::mutex> lock{mutex_};
                connects_.push_back(connection);
            };
            result.onDisconnect =
                [this](const rpc::ConnectionId connection, const rpc::ReleasedCallback* released, std::size_t count)
            {
                const std::lock_guard<std::mutex> lock{mutex_};
                disconnects_.push_back(connection);
                heldAtDisconnect_ += gHeldCalls.load();
                listsEmpty_ = listsEmpty_ && (released == nullptr) && (count == 0U);
            };
            return result;
        }

        bool connected(const rpc::ConnectionId connection) const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return std::find(connects_.begin(), connects_.end(), connection) != connects_.end();
        }

        /// The ids onConnect saw, in increasing order.
        std::vector<rpc::ConnectionId> connects() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            std::vector<rpc::ConnectionId> sorted = connects_;
            std::sort(sorted.begin(), sorted.end());
            return sorted;
        }

        /// The ids onDisconnect saw, in the order it saw them.
        std::vector<rpc::ConnectionId> disconnects() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return disconnects_;
        }

        /// The sum of the calls of hold() in progress at each onDisconnect.
        int heldAtDisconnect() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return heldAtDisconnect_;
        }

        /// Whether every onDisconnect got an empty list.
        bool listsEmpty() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return listsEmpty_;
        }

      private:
        mutable std::mutex mutex_;
        std::vector<rpc::ConnectionId> connects_;
        std::vector<rpc::ConnectionId> disconnects_;
        int heldAtDisconnect_ = 0;
        bool listsEmpty_ = true;
    };

    HookLog gHooks;

    /// What whoAmI() returns.
    struct Identity final
    {
        rpc::ConnectionId connection;

        /// 1 when onConnect saw the connection before this call.
        std::uint32_t seenByOnConnect;
    };

    using WhoAmI = Identity (*)();

    Identity whoAmI()
    {
        const rpc::ConnectionId connection = rpc::currentConnection();
        return Identity{connection, gHooks.connected(connection) ? 1U : 0U};
    }

    void hold()
    {
        ++gHeldCalls;
        static_cast<void>(gHoldGate.pass());
        --gHeldCalls;
    }

    /// A Server of whoAmI() and hold() on a new endpoint whose name starts with `prefix`, with gHooks.
    struct HookServer final
    {
        explicit HookServer(const char* const prefix)
            : endpoint{uniqueEndpoint(prefix)}, server{endpoint.c_str(), functions(), gHooks.options()}
        {
            // No client connected yet.
            gHooks.clear();
        }

        static rpc::FunctionCollection functions()
        {
            rpc::FunctionCollection result;
            result.bind("whoAmI", &whoAmI);
            result.bind("hold", &hold);
            return result;
        }

        std::string endpoint;
        rpc::Server server;
    };
} // namespace

TEST(RpcConnections, HooksAndServerFunctionsSeeOneIdPerConnection)
{
    HookServer server{"cnids"};
    rpc::Client first = rpc::connect(server.endpoint.c_str());
    rpc::Client second = rpc::connect(server.endpoint.c_str());
    const Identity one = first.get<WhoAmI>("whoAmI")();
    const Identity two = second.get<WhoAmI>("whoAmI")();
    EXPECT_EQ(one.seenByOnConnect, 1U);
    EXPECT_EQ(two.seenByOnConnect, 1U);
    EXPECT_TRUE((one.connection != rpc::NoConnection) && (two.connection != rpc::NoConnection));
    EXPECT_TRUE(one.connection != two.connection);
    EXPECT_EQ(rpc::currentConnection(), rpc::NoConnection);

    first.close();
    mpcabi::test::expectWithin([] { return !gHooks.disconnects().empty(); }, std::chrono::seconds{5},
                               "onDisconnect after close()");
    // The stop closes the other connection.
    server.server.requestStop();
    server.server.run();
    const std::vector<rpc::ConnectionId> both{one.connection, two.connection};
    EXPECT_TRUE(gHooks.disconnects() == both);
    EXPECT_TRUE(gHooks.connects() == both);
    EXPECT_TRUE(gHooks.listsEmpty());
}

TEST(RpcConnections, OnDisconnectWaitsForTheLastCall)
{
    const HookServer server{"cnlast"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto remoteHold = client.get<void (*)()>("hold");
    mpcabi::test::Thrown thrown{};
    bool waited = false;
    {
        mpcabi::test::ThreadGroup group;
        const mpcabi::test::OpenOnExit openOnExit{gHoldGate};
        group.spawn([remoteHold, &thrown] { thrown = thrownBy([remoteHold] { remoteHold(); }); });
        EXPECT_TRUE(gHoldGate.waitForArrivals(1, std::chrono::seconds{5}));
        client.close();
        group.joinAll();
        // hold() still runs on the server.
        waited = !mpcabi::test::waitUntil([] { return !gHooks.disconnects().empty(); }, std::chrono::milliseconds{300});
    }
    EXPECT_TRUE(waited);
    expectFailure(thrown, ThrewTransportError, LastErrorCode::Closed, {}, "the call that close() ended");
    mpcabi::test::expectWithin([] { return gHooks.disconnects().size() == 1U; }, std::chrono::seconds{5},
                               "onDisconnect once hold() returned");
    EXPECT_EQ(gHooks.heldAtDisconnect(), 0);
    mpcabi::clearLastError();
}

TEST(RpcConnections, ConnectStartedBeforeTheServerSucceeds)
{
    const std::string endpoint = uniqueEndpoint("cnearly");
    std::atomic<bool> connecting{false};
    std::int32_t sum = 0;
    mpcabi::test::ThreadGroup group;
    group.spawn(
        [&endpoint, &connecting, &sum]
        {
            connecting.store(true);
            // connect() waits up to ConnectOptions::handshakeTimeout (10 s) for the listener.
            rpc::Client client = rpc::connect(endpoint.c_str());
            sum = client.get<Binary>("add")(2, 3);
        });
    EXPECT_TRUE(mpcabi::test::waitUntil([&connecting] { return connecting.load(); }, std::chrono::seconds{5}));
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    const rpc::Server server{endpoint.c_str(), arithmetic()};
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);
    EXPECT_EQ(sum, 5);
}

TEST(RpcConnections, ServerObjectsTakeTheConfiguredAccess)
{
    rpc::ServerOptions serverOptions{};
    rpc::ConnectOptions connectOptions{};
#if defined(_WIN32)
    // Every account, the creator's included, gets read, write and execute only.
    serverOptions.access.objectNamespace = mpcabi::os::ObjectNamespace::Local;
    serverOptions.access.windowsSecurityDescriptor = "D:P(A;;GRGWGX;;;WD)";
    connectOptions.access = serverOptions.access;
#else
    serverOptions.access.posixMode = 0640U;
#endif
    const ArithmeticServer server{"cnaccess", serverOptions};
    rpc::Client client = rpc::connect(server.endpoint.c_str(), connectOptions);
    EXPECT_EQ(client.get<Binary>("add")(20, 22), 42);
#if !defined(_WIN32)
    // The listener keeps its name; the control block and link modes are B1's TransportCalls.RestrictedAccess* case.
    struct stat status
    {
    };
    EXPECT_EQ(::stat(("/dev/shm/" + server.endpoint + ".l").c_str(), &status), 0);
    EXPECT_EQ(status.st_mode & 0777U, 0640U);
#endif
}

TEST(RpcStats, CountersFollowConnectionsLinksAndFailedCalls)
{
    rpc::ServerOptions options{};
    options.maxResponderThreads = 1U;
    ArithmeticServer server{"ststats", options};
    const auto stats = [&server] { return server.server.stats(); };
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    rpc::Client other = rpc::connect(server.endpoint.c_str());
    mpcabi::test::expectWithin([&stats] { return stats().acceptedConnections == 2U; }, std::chrono::seconds{5},
                               "two accepted connections");

    // This thread takes the only server thread, so the first call of another thread is refused.
    EXPECT_EQ(client.get<Binary>("add")(1, 2), 3);
    EXPECT_EQ(client.stats().callLinks, 1U);
    EXPECT_EQ(client.stats().callbackLinks, 0U);
    mpcabi::test::Thrown refused{};
    {
        mpcabi::test::ThreadGroup group;
        group.spawn([&other, &refused]
                    { refused = thrownBy([&other] { static_cast<void>(other.get<Binary>("add")(1, 1)); }); });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    expectFailure(refused, ThrewRpcError, LastErrorCode::Exhausted, {"ServerOptions::maxResponderThreads"},
                  "a first call beyond the responder limit");
    mpcabi::test::expectWithin([&stats] { return stats().rejectedLinks == 1U; }, std::chrono::seconds{5},
                               "one rejected link");

    // A throw, a name the server does not bind, and another signature.
    for (const char* const name : {"throwing", "missing", "scale"})
    {
        static_cast<void>(thrownBy([&client, name] { static_cast<void>(client.get<Binary>(name)(1, 1)); }));
    }
    EXPECT_EQ(stats().failedDispatches, 3U);

    // A connect that the stop refuses.
    mpcabi::test::Thrown late{};
    {
        mpcabi::test::ThreadGroup group;
        mpcabi::test::AcceptStall stall;
        group.spawn([&server, &late]
                    { late = thrownBy([&server] { static_cast<void>(rpc::connect(server.endpoint.c_str())); }); });
        EXPECT_TRUE(stall.waitStalled());
        server.server.requestStop();
        stall.release();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    expectFailure(late, ThrewTransportError, LastErrorCode::Closed, {}, "a connect during the stop");
    mpcabi::test::expectWithin([&stats] { return stats().rejectedConnections == 1U; }, std::chrono::seconds{5},
                               "one rejected connection");
    EXPECT_EQ(stats().acceptedConnections, 2U);
    EXPECT_EQ(stats().brokenLinks, 0U);
    mpcabi::clearLastError();
}

namespace
{
    std::int32_t readPushed(const rpc::RemoteStackAddress<std::int32_t> value)
    {
        return *rpc::currentStackPointer(value);
    }

    std::int32_t sumPushed(const rpc::RemoteStackAddress<std::int32_t> values)
    {
        const std::int32_t* const data = rpc::currentStackPointer(values);
        std::int32_t sum = 0;
        for (std::size_t index = 0U; index < values.count(); ++index)
        {
            sum += data[index];
        }
        return sum;
    }

    std::uint32_t textLength(const rpc::RemoteStackAddress<char> text)
    {
        return static_cast<std::uint32_t>(std::strlen(rpc::currentCString(text)));
    }

    void fill(const rpc::RemoteStackAddress<std::int32_t> output, const std::int32_t value)
    {
        std::int32_t* const data = rpc::currentStackPointer(output);
        for (std::size_t index = 0U; index < output.count(); ++index)
        {
            data[index] = value;
        }
    }

    /// A Server of the functions above on a new endpoint whose name starts with `prefix`.
    struct ManualServer final
    {
        explicit ManualServer(const char* const prefix)
            : endpoint{uniqueEndpoint(prefix)}, server{endpoint.c_str(), functions()}
        {
        }

        static rpc::FunctionCollection functions()
        {
            rpc::FunctionCollection result;
            result.bind("readPushed", &readPushed);
            result.bind("sumPushed", &sumPushed);
            result.bind("textLength", &textLength);
            result.bind("fill", &fill);
            return result;
        }

        std::string endpoint;
        rpc::Server server;
    };

    using Length = std::uint32_t (*)(const char*);
    using QuietLength = std::uint32_t (*)(const char*) noexcept;

    std::uint32_t pushText(rpc::ManualCall<std::uint32_t>& call, const char* const text)
    {
        return call.invoke(call.pushCString(text));
    }
} // namespace

TEST(RpcManualCalls, PushedDataReachesTheServerFunction)
{
    const ManualServer server{"mcpush"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    {
        rpc::ManualCall<std::int32_t> call{client, "readPushed"};
        EXPECT_EQ(call.invoke(call.push(std::int32_t{42})), 42);
    }
    rpc::ManualCall<std::int32_t> sum{client, "sumPushed"};
    const std::array<std::int32_t, 3U> values{{1, 2, 3}};
    EXPECT_EQ(sum.invoke(sum.pushArray(values.data(), values.size())), 6);
    const std::vector<std::int32_t> vector{4, 5};
    EXPECT_EQ(sum.invoke(sum.pushContainer(vector)), 9);
    const std::list<std::int32_t> list{6, 7, 8};
    EXPECT_EQ(sum.invoke(sum.pushRange(list.begin(), list.end())), 21);

    rpc::ManualCall<std::uint32_t> text{client, "textLength"};
    EXPECT_EQ(text.invoke(text.pushCString("manual")), 6U);
    expectFailure(thrownBy([&text] { static_cast<void>(text.invoke(text.pushArray("abc", 3U))); }), ThrewRemoteError,
                  LastErrorCode::Remote, {"does not end with its terminator"}, "a string without its terminator");
    mpcabi::clearLastError();
}

TEST(RpcManualCalls, EachInvokeCopiesBackItsOwnOutputOnly)
{
    const ManualServer server{"mcoutput"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    rpc::ManualCall<void> call{client, "fill"};
    std::array<std::int32_t, 2U> first{};
    std::array<std::int32_t, 2U> second{};
    const rpc::RemoteStackAddress<std::int32_t> firstOutput = call.pushOutput(first.data(), first.size());
    call.invoke(firstOutput, std::int32_t{1});
    const rpc::RemoteStackAddress<std::int32_t> secondOutput = call.pushOutput(second.data(), second.size());
    call.invoke(secondOutput, std::int32_t{2});
    // The second invoke() started from an empty stack, so a copy-back of the first would overwrite `first`.
    EXPECT_EQ(secondOutput.offset(), firstOutput.offset());
    EXPECT_TRUE(first == (std::array<std::int32_t, 2U>{{1, 1}}));
    EXPECT_TRUE(second == (std::array<std::int32_t, 2U>{{2, 2}}));
}

TEST(RpcManualCalls, ManualFunctionsFailOnceTheirClientIsClosedOrGone)
{
    const ManualServer server{"mcclosed"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto loud = client.getManual<Length>("textLength", &pushText);
    const auto quiet = client.getManual<QuietLength>("textLength", &pushText);
    EXPECT_EQ(loud("four"), 4U);
    EXPECT_EQ(quiet("three"), 5U);
    client.close();
    expectFailure(thrownBy([&loud] { static_cast<void>(loud("x")); }), ThrewTransportError, LastErrorCode::Closed,
                  {"closed"}, "a manual function of a closed Client");
    mpcabi::clearLastError();
    expectPolicy(static_cast<std::int32_t>(quiet("x")), 0, LastErrorCode::Closed,
                 "a noexcept manual function of a closed Client");
    expectFailure(thrownBy([&client] { static_cast<void>(client.getManual<Length>("textLength", &pushText)); }),
                  ThrewTransportError, LastErrorCode::Closed, {"closed"}, "getManual() after close()");

    const auto orphan = [&server]
    {
        rpc::Client gone = rpc::connect(server.endpoint.c_str());
        return gone.getManual<Length>("textLength", &pushText);
    }();
    expectFailure(thrownBy([&orphan] { static_cast<void>(orphan("x")); }), ThrewTransportError, LastErrorCode::Closed,
                  {"gone"}, "a manual function whose Client is gone");
    mpcabi::clearLastError();
}

TEST(RpcManualCalls, StackReadersRunInServerFunctionsOnly)
{
    expectFailure(
        thrownBy([] { static_cast<void>(rpc::currentStackPointer(rpc::RemoteStackAddress<std::int32_t>{0U, 1U})); }),
        ThrewRpcError, LastErrorCode::RuntimeError, {"outside a server function"},
        "currentStackPointer() outside a server function");
    expectFailure(thrownBy([] { static_cast<void>(rpc::currentCString(rpc::RemoteStackAddress<char>{})); }),
                  ThrewRpcError, LastErrorCode::InvalidArgument, {"0 bytes"}, "currentCString() of no bytes");
}

TEST(RpcFunctionCollection, BindRefusesBadNamesAndFunctionsWithoutChange)
{
    rpc::FunctionCollection functions;
    functions.bind("add", &add);
    const std::string tooLong(rpc::MaxFunctionNameBytes, 'n');
    expectFailure(thrownBy([&functions] { functions.bind(nullptr, &add); }), ThrewRpcError, LastErrorCode::InvalidName,
                  {}, "a null name");
    expectFailure(thrownBy([&functions, &tooLong] { functions.bind(tooLong.c_str(), &add); }), ThrewRpcError,
                  LastErrorCode::InvalidName, {"MPCABI_MAX_FUNCTION_NAME_BYTES"}, "a name that does not fit");
    expectFailure(thrownBy([&functions] { functions.bind("__mpcabi_register_callback", &add); }), ThrewRpcError,
                  LastErrorCode::InvalidName, {"__mpcabi_"}, "a reserved name");
    expectFailure(thrownBy([&functions] { functions.bind("nothing", static_cast<Binary>(nullptr)); }), ThrewRpcError,
                  LastErrorCode::InvalidArgument, {"nothing", "null"}, "a null function");
    expectFailure(thrownBy([&functions] { functions.bind("add", &sub); }), ThrewRpcError,
                  LastErrorCode::InvalidArgument, {"add", "bound already"}, "a duplicate name");
    mpcabi::clearLastError();

    const std::string endpoint = uniqueEndpoint("fcbind");
    const rpc::Server server{endpoint.c_str(), functions};
    rpc::Client client = rpc::connect(endpoint.c_str());
    EXPECT_EQ(client.get<Binary>("add")(5, 3), 8);
    expectFailure(thrownBy([&client] { static_cast<void>(client.get<Binary>("nothing")(1, 1)); }), ThrewRpcError,
                  LastErrorCode::InvalidName, {}, "the name of a refused bind");
    mpcabi::clearLastError();
}

TEST(RpcFunctionCollection, ServerKeepsACopyOfTheCollection)
{
    const std::string endpoint = uniqueEndpoint("fccopy");
    auto functions = std::make_unique<rpc::FunctionCollection>();
    functions->bind("add", &add);
    const rpc::Server server{endpoint.c_str(), *functions};
    functions->bind("late", &sub);
    functions.reset();
    rpc::Client client = rpc::connect(endpoint.c_str());
    EXPECT_EQ(client.get<Binary>("add")(1, 2), 3);
    expectFailure(thrownBy([&client] { static_cast<void>(client.get<Binary>("late")(1, 2)); }), ThrewRpcError,
                  LastErrorCode::InvalidName, {"late"}, "a name bound after the server started");
    mpcabi::clearLastError();
}

TEST(RpcTypeRegistration, DeclarationsConflictByTypeAndByName)
{
    rpc::TypeRegistration types;
    types.registerCallbackType<void (*)(std::int32_t)>("OnInt");
    types.registerCallbackType<void (*)(std::int32_t)>("OnInt");
    expectFailure(thrownBy([&types] { types.registerCallbackType<void (*)(std::int32_t)>("OnNumber"); }), ThrewRpcError,
                  LastErrorCode::InvalidArgument, {"OnNumber", "OnInt"}, "a second name of a type");
    expectFailure(thrownBy([&types] { types.registerCallbackType<void (*)(double)>("OnInt"); }), ThrewRpcError,
                  LastErrorCode::InvalidArgument, {"OnInt"}, "a name of another type");
    expectFailure(thrownBy([&types] { types.registerCallbackType<void (*)(double)>(nullptr); }), ThrewRpcError,
                  LastErrorCode::InvalidName, {}, "a null name");
    mpcabi::clearLastError();
}

TEST(RpcTypeRegistration, UseTypesRunsTheInitHooks)
{
    const rpc::FunctionCollection gauges{rpc::UseTypes<Gauge, std::int32_t>{}};
    expectFailure(thrownBy([] { const rpc::FunctionCollection both{rpc::UseTypes<Gauge, Meter>{}}; }), ThrewRpcError,
                  LastErrorCode::InvalidArgument, {"OnReading"}, "two init hooks that declare one name");
    // connect() runs the hooks before it looks for a server.
    const std::string endpoint = uniqueEndpoint("trnobody");
    expectFailure(thrownBy(
                      [&endpoint] {
                          static_cast<void>(
                              rpc::connect(endpoint.c_str(), rpc::ConnectOptions{}, rpc::UseTypes<Gauge, Meter>{}));
                      }),
                  ThrewRpcError, LastErrorCode::InvalidArgument, {"OnReading"}, "a connect whose init hooks conflict");
    mpcabi::clearLastError();
}

TEST(RpcTraits, BoolIsReadAsAByteComparedWithZero)
{
    mpcabi::rpc::detail::SharedStack stack{256U};
    rpc::CallWriter writer{stack, nullptr};
    writer.write(static_cast<unsigned char>(2U));
    const rpc::RemoteStackAddress<std::int32_t> pushed = writer.push(std::int32_t{99});
    writer.write(static_cast<unsigned char>(0U));
    rpc::CallReader reader{stack, nullptr};
    EXPECT_TRUE(rpc::readArgument<bool>(reader));
    // push() put its value in the data region, so it shifted no value.
    EXPECT_FALSE(rpc::readArgument<bool>(reader));
    EXPECT_EQ(*reader.pointer(pushed), 99);
}

TEST(RpcTraits, CopyBackReachesTheCaller)
{
    const ArithmeticServer server{"trcopyback"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    std::array<std::int32_t, 3U> values{{1, 2, 3}};
    client.get<void (*)(Doubled)>("doubleAll")(Doubled{values.data(), values.size()});
    EXPECT_EQ(values[0], 2);
    EXPECT_EQ(values[1], 4);
    EXPECT_EQ(values[2], 6);
}

namespace
{
    /// What a server function saw of the stub it called.
    struct StubOutcome final
    {
        std::int32_t result;
        std::int32_t code;

        /// 1 when the last error's message carries the handler's text.
        std::uint32_t textCarried;
    };

    StubOutcome fireFailing(const OnFailing callback)
    {
        mpcabi::clearLastError();
        const std::int32_t result = callback(FailingToken{1});
        return StubOutcome{result, codeOf(mpcabi::lastErrorCode()),
                           (std::strstr(mpcabi::lastErrorMessage(), "boom from the handler") != nullptr) ? 1U : 0U};
    }

    /// Where the server keeps its value, which it passes by address.
    const std::int32_t gServerValue = 7;

    /// The pointer the server function got, and the one the client's handler got. A server thread writes gServerGot
    /// before it replies, so the reply orders the test's read. It is atomic because ThreadSanitizer misses that order:
    /// client and server map the link at two addresses.
    std::atomic<const std::int32_t*> gServerGot{nullptr};
    const std::int32_t* gHandlerGot = nullptr;

    void takePointer(const std::int32_t* const pointer)
    {
        gServerGot = pointer;
    }

    void firePointer(const OnPointer callback)
    {
        callback(&gServerValue, PointerTag{0});
    }

    /// The server threads that ran fireNested() and innerValue(); atomic for the reason given at gServerGot.
    std::atomic<std::thread::id> gOuterThread{};
    std::atomic<std::thread::id> gInnerThread{};

    std::int32_t fireNested(const OnNested callback, const NestedToken token)
    {
        gOuterThread = std::this_thread::get_id();
        return callback(token);
    }

    std::int32_t innerValue(const rpc::RemoteStackAddress<std::int32_t> value)
    {
        gInnerThread = std::this_thread::get_id();
        return *rpc::currentStackPointer(value);
    }

    /// A Server of the functions above, with a stub set for each callback type.
    struct HandlerServer final
    {
        explicit HandlerServer(const char* const prefix)
            : endpoint{uniqueEndpoint(prefix)}, server{endpoint.c_str(), functions(), options()}
        {
        }

        static rpc::FunctionCollection functions()
        {
            rpc::FunctionCollection result;
            result.bind("fireFailing", &fireFailing);
            result.bind("takePointer", &takePointer);
            result.bind("firePointer", &firePointer);
            result.bind("fireNested", &fireNested);
            result.bind("innerValue", &innerValue);
            return result;
        }

        static rpc::ServerOptions options()
        {
            rpc::ServerOptions result{};
            result.callbackStubs = rpc::CallbackStubs{
                rpc::CallbackStubSet<OnFailing, 2U>{"OnFailing"}, rpc::CallbackStubSet<OnPointer, 2U>{"OnPointer"},
                rpc::CallbackStubSet<OnServerSide, 2U>{"OnSides"}, rpc::CallbackStubSet<OnNested, 2U>{"OnNested"}};
            return result;
        }

        std::string endpoint;
        rpc::Server server;
    };
} // namespace

TEST(RpcErrors, ThrowingHandlerGivesTheStubThePolicyValueWithRemote)
{
    const HandlerServer server{"erhandler"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const OnFailing callback =
        client.registerCallback<OnFailing>("OnFailing", [](rpc::CallbackCall&, FailingToken) -> std::int32_t
                                           { throw std::runtime_error{"boom from the handler"}; });
    const StubOutcome outcome = client.get<StubOutcome (*)(OnFailing)>("fireFailing")(callback);
    // CallbackPolicy<OnFailing> returns -3.
    EXPECT_EQ(outcome.result, -3);
    EXPECT_EQ(outcome.code, codeOf(LastErrorCode::Remote));
    EXPECT_EQ(outcome.textCarried, 1U);
}

TEST(RpcTraits, PointerArgumentsArriveRaw)
{
    const HandlerServer server{"trraw"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const std::int32_t clientValue = 3;
    client.get<void (*)(const std::int32_t*)>("takePointer")(&clientValue);
    EXPECT_TRUE(gServerGot.load() == &clientValue);
    const OnPointer callback = client.registerCallback<OnPointer>(
        "OnPointer", [](rpc::CallbackCall&, const std::int32_t* const pointer, PointerTag) { gHandlerGot = pointer; });
    client.get<void (*)(OnPointer)>("firePointer")(callback);
    EXPECT_TRUE(gHandlerGot == &gServerValue);
}

TEST(RpcFingerprints, CallbackSignatureUnlikeTheStubsFails)
{
    const HandlerServer server{"fpcallback"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    expectFailure(thrownBy(
                      [&client] {
                          static_cast<void>(client.registerCallback<OnClientSide>(
                              "OnSides", [](rpc::CallbackCall&, ClientSideToken) {}));
                      }),
                  ThrewRpcError, LastErrorCode::ProtocolMismatch, {"\"OnSides\"", "fingerprint"},
                  "a registration whose signature differs from the server's stubs");
    EXPECT_EQ(client.stats().registrations, 0U);
    EXPECT_EQ(server.server.stats().stubEntries, 0U);
    mpcabi::clearLastError();
}

TEST(RpcManualCalls, ManualCallInsideAHandlerRunsNested)
{
    const HandlerServer server{"mcnested"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const OnNested callback =
        client.registerCallback<OnNested>("OnNested",
                                          [&client](rpc::CallbackCall&, const NestedToken token)
                                          {
                                              rpc::ManualCall<std::int32_t> call{client, "innerValue"};
                                              return call.invoke(call.push(token.value + 1));
                                          });
    EXPECT_EQ(client.get<std::int32_t (*)(OnNested, NestedToken)>("fireNested")(callback, NestedToken{41}), 42);
    // The server thread that waits for the handler's reply serves the call the handler made.
    EXPECT_TRUE(gInnerThread.load() == gOuterThread.load());
}
