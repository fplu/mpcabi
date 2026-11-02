// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Callbacks of the rpc API: where handlers run, stub capacity and naming, distinct registrations,
// copy-backs, C strings, heap pointers, unregistering, guards, and the pointers that onCallbackReleased and
// onDisconnect report. Stub tables are process-wide, so each callback type below belongs to one test, except OnTicket
// and OnGuarded, which keep one wire name and CopyCString list.

#include "support/transport_harness.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <gtest/gtest.h>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
    /// A buffer of the server that the client's handler changes; a copy-back carries the change to the server.
    struct IntBuffer final
    {
        std::int32_t* data;
        std::size_t count;
    };

    /// Parameters private to one callback type each.
    struct Ticket final
    {
        std::int32_t value;
    };

    struct ClosedToken final
    {
        std::int32_t value;
    };

    struct SlotToken final
    {
        std::int32_t value;
    };

    struct WideToken final
    {
        std::int32_t value;
    };

    struct NamedToken final
    {
        std::int32_t value;
    };

    struct OtherToken final
    {
        std::int32_t value;
    };

    struct CounterToken final
    {
        std::int32_t value;
    };

    struct RawTag final
    {
        std::int32_t value;
    };

    struct CopiedTag final
    {
        std::int32_t value;
    };

    struct BlockTag final
    {
        std::int32_t value;
    };

    struct LeftToken final
    {
        std::int32_t value;
    };

    struct RightToken final
    {
        std::int32_t value;
    };

    struct PairedToken final
    {
        std::int32_t value;
    };

    struct UnboundToken final
    {
        std::int32_t value;
    };

    struct UnboundNameToken final
    {
        std::int32_t value;
    };

    struct HeldToken final
    {
        std::int32_t value;
    };

    struct GuardToken final
    {
        std::int32_t value;
    };

    struct NestToken final
    {
        std::int32_t value;
    };

    struct InnerToken final
    {
        std::int32_t value;
    };

    struct EastToken final
    {
        std::int32_t value;
    };

    struct WestToken final
    {
        std::int32_t value;
    };

    /// One callback type per stub table that RegistrationsReachTheLimitWhileReleasesWaitInTheRing fills.
    template <std::size_t TTable>
    struct FillToken final
    {
        std::int32_t value;
    };

    using OnTicket = std::int32_t (*)(Ticket);
    using OnClosed = std::int32_t (*)(ClosedToken);
    using OnSlot = void (*)(SlotToken);
    using OnWide = std::int32_t (*)(WideToken);
    using OnNamed = void (*)(const char*, NamedToken);
    using OnOther = void (*)(OtherToken);
    using OnCounter = std::int32_t (*)(CounterToken);
    using OnBuffer = void (*)(IntBuffer);
    using OnRawText = std::int32_t (*)(const char*, RawTag);
    using OnCopiedText = std::int32_t (*)(const char*, CopiedTag);
    using OnBlock = std::int32_t (*)(const std::int32_t*, BlockTag);
    using OnLeft = void (*)(LeftToken);
    using OnRight = void (*)(RightToken);
    using OnPaired = std::int32_t (*)(PairedToken);
    using OnUnbound = void (*)(UnboundToken);
    using OnUnboundName = void (*)(UnboundNameToken);
    using OnHeld = void (*)(HeldToken);
    using OnGuarded = std::int32_t (*)(GuardToken);
    using OnNest = std::int32_t (*)(NestToken);
    using OnInner = void (*)(InnerToken);
    using OnEast = std::int32_t (*)(EastToken);
    using OnWest = std::int32_t (*)(WestToken);

    template <std::size_t TTable>
    using OnFill = void (*)(FillToken<TTable>);
} // namespace

namespace mpcabi::rpc
{
    template <>
    struct IpcTypeTraits<IntBuffer>
    {
        static constexpr TransferKind Kind = TransferKind::Custom;

        struct Adapter final
        {
            static void writeArgument(CallWriter& writer, const IntBuffer& buffer)
            {
                const RemoteStackAddress<std::int32_t> address = writer.pushArray(buffer.data, buffer.count);
                writer.copyBackOnReturn(buffer.data, address);
                writer.write(address);
            }

            static IntBuffer readArgument(CallReader& reader)
            {
                const auto address = reader.read<RemoteStackAddress<std::int32_t>>();
                return IntBuffer{reader.pointer(address), address.count()};
            }
        };
    };

    // A FunctionCollection of UseTypes<WideToken> adds 8 stubs of OnWide.
    template <>
    struct IpcTypeTraits<WideToken>
    {
        static constexpr TransferKind Kind = TransferKind::Value;

        static void init(TypeRegistration& types)
        {
            types.add(CallbackStubSet<OnWide, 8U>{"OnWide"});
        }
    };

    template <>
    struct CallbackPolicy<OnClosed>
    {
        static std::int32_t onFailure(LastErrorCode /*code*/, const char* /*message*/) noexcept
        {
            return -7;
        }
    };

    template <>
    struct CallbackPolicy<OnCopiedText>
    {
        static std::int32_t onFailure(LastErrorCode /*code*/, const char* /*message*/) noexcept
        {
            return -1;
        }
    };
} // namespace mpcabi::rpc

namespace
{
    namespace rpc = mpcabi::rpc;
    using mpcabi::LastErrorCode;
    using mpcabi::test::expectFailure;
    using mpcabi::test::ThrewRpcError;
    using mpcabi::test::thrownBy;
    using mpcabi::test::uniqueEndpoint;

    /// Callback pointers that server functions keep for the test to call later, as a server keeps them.
    template <typename T>
    class Kept final
    {
      public:
        void add(const T callback)
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            callbacks_.push_back(callback);
        }

        std::vector<T> all() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return callbacks_;
        }

        void clear()
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            callbacks_.clear();
        }

      private:
        mutable std::mutex mutex_;
        std::vector<T> callbacks_;
    };

    Kept<OnTicket> gTickets;
    Kept<OnClosed> gClosed;
    Kept<OnWide> gWide;
    Kept<OnLeft> gLeft;
    Kept<OnRight> gRight;

    std::int32_t fireTicket(const OnTicket callback, const Ticket ticket)
    {
        return callback(ticket);
    }

    void keepTicket(const OnTicket callback)
    {
        gTickets.add(callback);
    }

    std::mutex gRecordedMutex;
    std::thread::id gRecordedThread{};

    /// Records the server thread that runs it.
    void recordThread()
    {
        const std::lock_guard<std::mutex> lock{gRecordedMutex};
        gRecordedThread = std::this_thread::get_id();
    }

    void keepClosed(const OnClosed callback)
    {
        gClosed.add(callback);
    }

    void keepWide(const OnWide callback)
    {
        gWide.add(callback);
    }

    void keepSides(const OnLeft left, const OnRight right)
    {
        if (left != nullptr)
        {
            gLeft.add(left);
        }
        if (right != nullptr)
        {
            gRight.add(right);
        }
    }

    std::int32_t fireCounter(const OnCounter callback)
    {
        return callback(CounterToken{0});
    }

    /// The sum of a buffer of the server after the handler changed it.
    std::int32_t fillBuffer(const OnBuffer callback)
    {
        std::array<std::int32_t, 3U> values{{1, 2, 3}};
        callback(IntBuffer{values.data(), values.size()});
        return values[0] + values[1] + values[2];
    }

    /// No terminator: reading past its 4 bytes would run out of the array.
    const char gUnterminated[4] = {'a', 'b', 'c', 'd'};

    std::int32_t fireRaw(const OnRawText callback)
    {
        return callback(gUnterminated, RawTag{0});
    }

    /// The result of a stub call and the last error it left.
    struct Outcome final
    {
        std::int32_t result;
        std::int32_t code;
    };

    Outcome fireCopied(const OnCopiedText callback, const std::uint32_t length)
    {
        const std::string text(length, 'x');
        mpcabi::clearLastError();
        const std::int32_t result = callback(text.c_str(), CopiedTag{0});
        return Outcome{result, static_cast<std::int32_t>(mpcabi::lastErrorCode())};
    }

    /// Two arrays at addresses the handler can check: the first stands for a heap, the second lies outside it.
    std::array<std::int32_t, 4U> gInside{{10, 20, 30, 40}};
    std::array<std::int32_t, 1U> gOutside{{99}};

    std::int32_t firePaired(const OnPaired callback, const PairedToken token)
    {
        return callback(token);
    }

    /// Functions of the client that stand for a stub once paired with it; they never run in the tests.
    std::int32_t pairedLocal(const PairedToken token)
    {
        return -token.value;
    }

    std::int32_t unpairedLocal(const PairedToken token)
    {
        return token.value;
    }

    /// The connection of the calling client.
    rpc::ConnectionId connectionOfCall()
    {
        return rpc::currentConnection();
    }

    std::int32_t fireGuarded(const OnGuarded callback, const GuardToken token)
    {
        return callback(token);
    }

    std::int32_t fireNest(const OnNest callback, const NestToken token)
    {
        return callback(token);
    }

    std::int32_t fireEast(const OnEast callback, const EastToken token)
    {
        return callback(token);
    }

    std::int32_t fireWest(const OnWest callback, const WestToken token)
    {
        return callback(token);
    }

    std::int32_t fireBlock(const OnBlock callback, const std::int32_t index)
    {
        const std::int32_t* const pointer = (index < 0) ? gOutside.data() : &gInside[static_cast<std::size_t>(index)];
        return callback(pointer, BlockTag{0});
    }

    /// heap::SharedHeap's containment query over gInside.
    struct InsideHeap final
    {
        bool contains(const void* const pointer) const noexcept
        {
            const auto* const begin = static_cast<const void*>(gInside.data());
            const auto* const end = static_cast<const void*>(gInside.data() + gInside.size());
            return (!std::less<const void*>{}(pointer, begin)) && std::less<const void*>{}(pointer, end);
        }
    };

    /// heap::ServerHeap's and heap::ClientHeap's heap() accessor.
    struct InsideHeapOwner final
    {
        const InsideHeap& heap() const noexcept
        {
            return shared;
        }

        InsideHeap shared;
    };

    rpc::FunctionCollection functions()
    {
        rpc::FunctionCollection result{rpc::UseTypes<WideToken>{}};
        result.bind("fireTicket", &fireTicket);
        result.bind("keepTicket", &keepTicket);
        result.bind("keepClosed", &keepClosed);
        result.bind("keepWide", &keepWide);
        result.bind("keepSides", &keepSides);
        result.bind("fireCounter", &fireCounter);
        result.bind("fillBuffer", &fillBuffer);
        result.bind("fireRaw", &fireRaw);
        result.bind("fireCopied", &fireCopied);
        result.bind("fireBlock", &fireBlock);
        result.bind("firePaired", &firePaired);
        result.bind("connectionOfCall", &connectionOfCall);
        result.bind("fireGuarded", &fireGuarded);
        result.bind("fireNest", &fireNest);
        result.bind("fireEast", &fireEast);
        result.bind("fireWest", &fireWest);
        return result;
    }

    /// The stub sets of the tests that share a server shape.
    rpc::ServerOptions options()
    {
        rpc::ServerOptions result{};
        result.callbackStubs =
            rpc::CallbackStubs{rpc::CallbackStubSet<OnTicket, 4U>{"OnTicket"},
                               rpc::CallbackStubSet<OnClosed, 2U>{"OnClosed"},
                               rpc::CallbackStubSet<OnWide, 4U>{"OnWide"},
                               rpc::CallbackStubSet<OnCounter, 4U>{"OnCounter"},
                               rpc::CallbackStubSet<OnBuffer, 2U>{"OnBuffer"},
                               rpc::CallbackStubSet<OnRawText, 2U>{"OnRawText"},
                               rpc::CallbackStubSet<OnCopiedText, 2U>{"OnCopiedText", rpc::CopyCString<0U>{}},
                               rpc::CallbackStubSet<OnBlock, 2U>{"OnBlock"},
                               rpc::CallbackStubSet<OnLeft, 4U>{"OnLeft"},
                               rpc::CallbackStubSet<OnRight, 4U>{"OnRight"},
                               rpc::CallbackStubSet<OnPaired, 2U>{"OnPaired"},
                               rpc::CallbackStubSet<OnGuarded, 4U>{"OnGuarded"},
                               rpc::CallbackStubSet<OnNest, 1U>{"OnNest"},
                               rpc::CallbackStubSet<OnInner, 1U>{"OnInner"},
                               rpc::CallbackStubSet<OnEast, 1U>{"OnEast"},
                               rpc::CallbackStubSet<OnWest, 1U>{"OnWest"}};
        return result;
    }

    /// A Server of functions() on a new endpoint whose name starts with `prefix`.
    struct CallbackServer final
    {
        explicit CallbackServer(const char* const prefix, const rpc::ServerOptions& serverOptions = options())
            : endpoint{uniqueEndpoint(prefix)}, server{endpoint.c_str(), functions(), serverOptions}
        {
        }

        std::string endpoint;
        rpc::Server server;
    };

    /// Calls `callback` with `argument` on a new thread, as a thread of the server that keeps it, and returns what it
    /// returned and the last error it left there.
    template <typename T, typename TArgument>
    Outcome fireOnAThread(const T callback, const TArgument argument)
    {
        Outcome outcome{0, 0};
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [callback, argument, &outcome]
            {
                mpcabi::clearLastError();
                outcome.result = callback(argument);
                outcome.code = static_cast<std::int32_t>(mpcabi::lastErrorCode());
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
        return outcome;
    }

    /// RegistrationsReachTheLimitWhileReleasesWaitInTheRing: MPCABI_MAX_CALLBACK_OBJECT_COUNT registrations and two
    /// unregistered ones whose stubs the server still holds, in tables of at most MPCABI_MAX_CALLBACK_SLOT_COUNT stubs.
    constexpr std::size_t FillStubs = rpc::MaxCallbackObjectCount + 2U;
    constexpr std::size_t FillStubsPerTable = (std::min)(rpc::MaxCallbackSlotCount, FillStubs);
    constexpr std::size_t FillTables = (FillStubs + FillStubsPerTable - 1U) / FillStubsPerTable;

    /// The test skips a configuration that needs more tables.
    constexpr std::size_t MaxFillTables = 8U;
    using FillTableIndexes = std::make_index_sequence<(std::min)(FillTables, MaxFillTables)>;

    std::string fillName(const std::size_t table)
    {
        return "OnFill" + std::to_string(table);
    }

    template <std::size_t... TTables>
    rpc::CallbackStubs fillStubSets(std::index_sequence<TTables...> /*tables*/)
    {
        return rpc::CallbackStubs{
            rpc::CallbackStubSet<OnFill<TTables>, FillStubsPerTable>{fillName(TTables).c_str()}...};
    }

    template <std::size_t TTable>
    void registerFill(rpc::Client& client)
    {
        static_cast<void>(client.registerCallback<OnFill<TTable>>(fillName(TTable).c_str(),
                                                                  [](rpc::CallbackCall&, FillToken<TTable>) {}));
    }

    template <std::size_t... TTables>
    constexpr std::array<void (*)(rpc::Client&), sizeof...(TTables)>
    fillRegistrations(std::index_sequence<TTables...> /*tables*/)
    {
        return {{&registerFill<TTables>...}};
    }

    /// Element t registers a callback of table t.
    constexpr auto RegisterFill = fillRegistrations(FillTableIndexes{});
} // namespace

TEST(RpcCallbacks, HandlerRunsOnTheThreadWhoseCallFiresIt)
{
    const CallbackServer server{"cbcaller"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    std::thread::id handlerThread{};
    // Registered on this thread.
    const OnTicket callback =
        client.registerCallback<OnTicket>("OnTicket",
                                          [&handlerThread](rpc::CallbackCall&, const Ticket ticket)
                                          {
                                              handlerThread = std::this_thread::get_id();
                                              return ticket.value + 1;
                                          });
    const auto remoteFire = client.get<std::int32_t (*)(OnTicket, Ticket)>("fireTicket");
    std::thread::id caller{};
    std::int32_t result = 0;
    {
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [remoteFire, callback, &caller, &result]
            {
                caller = std::this_thread::get_id();
                result = remoteFire(callback, Ticket{41});
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(result, 42);
    EXPECT_TRUE(handlerThread == caller);
    EXPECT_EQ(client.stats().registrations, 1U);
    EXPECT_EQ(server.server.stats().stubEntries, 1U);
}

TEST(RpcCallbacks, KeptPointerRunsOnACallbackThreadInFiringOrder)
{
    gTickets.clear();
    const CallbackServer server{"cborder"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    std::mutex mutex;
    std::vector<std::pair<std::thread::id, std::int32_t>> seen;
    const OnTicket callback =
        client.registerCallback<OnTicket>("OnTicket",
                                          [&mutex, &seen](rpc::CallbackCall&, const Ticket ticket)
                                          {
                                              const std::lock_guard<std::mutex> lock{mutex};
                                              seen.emplace_back(std::this_thread::get_id(), ticket.value);
                                              return ticket.value * 2;
                                          });
    client.get<void (*)(OnTicket)>("keepTicket")(callback);
    ASSERT_EQ(gTickets.all().size(), 1U);
    const OnTicket kept = gTickets.all()[0];
    std::thread::id firing{};
    std::array<std::int32_t, 5U> results{};
    {
        // A thread of the server: none of its calls nests in a call of the client.
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [kept, &firing, &results]
            {
                firing = std::this_thread::get_id();
                for (std::size_t index = 0U; index < results.size(); ++index)
                {
                    results[index] = kept(Ticket{static_cast<std::int32_t>(index + 1U)});
                }
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    const std::lock_guard<std::mutex> lock{mutex};
    ASSERT_EQ(seen.size(), 5U);
    for (std::size_t index = 0U; index < seen.size(); ++index)
    {
        EXPECT_EQ(seen[index].second, static_cast<std::int32_t>(index + 1U));
        EXPECT_TRUE(seen[index].first == seen[0].first);
        EXPECT_EQ(results[index], static_cast<std::int32_t>(2U * (index + 1U)));
    }
    EXPECT_TRUE(seen[0].first != firing);
    EXPECT_TRUE(seen[0].first != std::this_thread::get_id());
}

TEST(RpcCallbacks, CallFromAKeptPointersHandlerRunsOnTheFiringThread)
{
    gTickets.clear();
    // A server of its own: the shared shape binds MPCABI_MAX_FUNCTION_COUNT functions under the small-limits preset.
    rpc::FunctionCollection recordFunctions{};
    recordFunctions.bind("keepTicket", &keepTicket);
    recordFunctions.bind("recordThread", &recordThread);
    rpc::ServerOptions serverOptions{};
    serverOptions.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnTicket, 4U>{"OnTicket"}};
    const std::string endpoint = uniqueEndpoint("cbrecord");
    const rpc::Server server{endpoint.c_str(), recordFunctions, serverOptions};
    rpc::Client client = rpc::connect(endpoint.c_str());
    const auto remoteRecordThread = client.get<void (*)()>("recordThread");
    const OnTicket callback =
        client.registerCallback<OnTicket>("OnTicket",
                                          [remoteRecordThread](rpc::CallbackCall&, const Ticket ticket)
                                          {
                                              remoteRecordThread();
                                              return ticket.value;
                                          });
    client.get<void (*)(OnTicket)>("keepTicket")(callback);
    ASSERT_EQ(gTickets.all().size(), 1U);
    const OnTicket kept = gTickets.all()[0];
    std::thread::id firing{};
    std::int32_t result = 0;
    {
        // A thread of the server fires the kept pointer; the handler's call of recordThread() nests in that firing.
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [kept, &firing, &result]
            {
                firing = std::this_thread::get_id();
                result = kept(Ticket{1});
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(result, 1);
    const std::lock_guard<std::mutex> lock{gRecordedMutex};
    EXPECT_TRUE(gRecordedThread == firing);
}

TEST(RpcCallbacks, EachClientSeesOnlyItsOwnEvents)
{
    gTickets.clear();
    const CallbackServer server{"cbclients"};
    rpc::Client first = rpc::connect(server.endpoint.c_str());
    rpc::Client second = rpc::connect(server.endpoint.c_str());
    std::atomic<std::int32_t> firstSeen{0};
    std::atomic<std::int32_t> secondSeen{0};
    const OnTicket firstCallback =
        first.registerCallback<OnTicket>("OnTicket",
                                         [&firstSeen](rpc::CallbackCall&, const Ticket ticket)
                                         {
                                             firstSeen += ticket.value;
                                             return 1;
                                         });
    const OnTicket secondCallback =
        second.registerCallback<OnTicket>("OnTicket",
                                          [&secondSeen](rpc::CallbackCall&, const Ticket ticket)
                                          {
                                              secondSeen += ticket.value;
                                              return 2;
                                          });
    EXPECT_TRUE(firstCallback != secondCallback);
    first.get<void (*)(OnTicket)>("keepTicket")(firstCallback);
    second.get<void (*)(OnTicket)>("keepTicket")(secondCallback);
    const std::vector<OnTicket> kept = gTickets.all();
    ASSERT_EQ(kept.size(), 2U);
    EXPECT_EQ(fireOnAThread(kept[0], Ticket{10}).result, 1);
    EXPECT_EQ(fireOnAThread(kept[1], Ticket{20}).result, 2);
    EXPECT_EQ(firstSeen.load(), 10);
    EXPECT_EQ(secondSeen.load(), 20);
}

TEST(RpcCallbacks, FiringAfterCloseGivesThePolicyValueWithClosed)
{
    gClosed.clear();
    const CallbackServer server{"cbclosed"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const OnClosed callback = client.registerCallback<OnClosed>(
        "OnClosed", [](rpc::CallbackCall&, const ClosedToken token) { return token.value; });
    client.get<void (*)(OnClosed)>("keepClosed")(callback);
    ASSERT_EQ(gClosed.all().size(), 1U);
    const OnClosed kept = gClosed.all()[0];
    EXPECT_EQ(fireOnAThread(kept, ClosedToken{5}).result, 5);
    client.close();
    // The server freed the stub once the connection's onDisconnect ran.
    mpcabi::test::expectWithin([&server] { return server.server.stats().stubEntries == 0U; }, std::chrono::seconds{5},
                               "the stub freed after close()");
    const Outcome outcome = fireOnAThread(kept, ClosedToken{6});
    EXPECT_EQ(outcome.result, -7);
    EXPECT_EQ(outcome.code, static_cast<std::int32_t>(LastErrorCode::Closed));
}

TEST(RpcCallbacks, SetCapacityHoldsAcrossClients)
{
    rpc::ServerOptions serverOptions{};
    serverOptions.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnSlot, 3U>{"OnSlot"}};
    const CallbackServer server{"cbcapacity", serverOptions};
    rpc::Client first = rpc::connect(server.endpoint.c_str());
    rpc::Client second = rpc::connect(server.endpoint.c_str());
    const auto handler = [](rpc::CallbackCall&, SlotToken) {};
    const OnSlot released = first.registerCallback<OnSlot>("OnSlot", handler);
    static_cast<void>(first.registerCallback<OnSlot>("OnSlot", handler));
    static_cast<void>(second.registerCallback<OnSlot>("OnSlot", handler));
    expectFailure(
        thrownBy([&second, &handler] { static_cast<void>(second.registerCallback<OnSlot>("OnSlot", handler)); }),
        ThrewRpcError, LastErrorCode::Exhausted, {"\"OnSlot\"", "all 3 stubs", "MPCABI_MAX_CALLBACK_SLOT_COUNT"},
        "a fourth registration of a set of 3 stubs");
    EXPECT_EQ(first.stats().registrations, 2U);
    EXPECT_EQ(second.stats().registrations, 1U);
    EXPECT_EQ(server.server.stats().stubEntries, 3U);
    first.unregisterCallback(released);
    EXPECT_EQ(first.stats().registrations, 1U);
    mpcabi::test::expectWithin([&server] { return server.server.stats().stubEntries == 2U; }, std::chrono::seconds{5},
                               "the server freeing the unregistered stub");
    EXPECT_TRUE(second.registerCallback<OnSlot>("OnSlot", handler) == released);
    expectFailure(thrownBy([&first, released] { first.unregisterCallback(released); }), ThrewRpcError,
                  LastErrorCode::InvalidArgument, {"not registered"}, "a second unregister of one pointer");
    mpcabi::clearLastError();
}

TEST(RpcCallbacks, ReleaseHookReportsAPointerThatNoRegistrationGetsMeanwhile)
{
    mpcabi::test::Gate hookGate;
    std::mutex mutex;
    std::vector<std::pair<rpc::ConnectionId, rpc::ReleasedCallback>> reported;
    rpc::ServerOptions serverOptions{};
    serverOptions.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnHeld, 2U>{"OnHeld"}};
    serverOptions.onCallbackReleased =
        [&mutex, &reported, &hookGate](const rpc::ConnectionId connection, const rpc::ReleasedCallback& released)
    {
        {
            const std::lock_guard<std::mutex> lock{mutex};
            reported.emplace_back(connection, released);
        }
        static_cast<void>(hookGate.pass());
    };
    const CallbackServer server{"cbhook", serverOptions};
    rpc::Client first = rpc::connect(server.endpoint.c_str());
    rpc::Client second = rpc::connect(server.endpoint.c_str());
    const auto handler = [](rpc::CallbackCall&, HeldToken) {};
    const OnHeld released = first.registerCallback<OnHeld>("OnHeld", handler);
    const OnHeld kept = first.registerCallback<OnHeld>("OnHeld", handler);
    bool held = false;
    mpcabi::test::Thrown whileHeld{};
    {
        const mpcabi::test::OpenOnExit openOnExit{hookGate};
        first.unregisterCallback(released);
        // The hook holds the watcher of the first connection only; the second has its own.
        held = hookGate.waitForArrivals(1, std::chrono::seconds{5});
        whileHeld =
            thrownBy([&second, &handler] { static_cast<void>(second.registerCallback<OnHeld>("OnHeld", handler)); });
    }
    EXPECT_TRUE(held);
    expectFailure(whileHeld, ThrewRpcError, LastErrorCode::Exhausted, {"all 2 stubs"},
                  "a registration while the hook reports the only stub not bound");
    mpcabi::test::expectWithin([&server] { return server.server.stats().stubEntries == 1U; }, std::chrono::seconds{5},
                               "the server freeing the stub once the hook returned");
    EXPECT_TRUE(second.registerCallback<OnHeld>("OnHeld", handler) == released);
    const rpc::ConnectionId firstConnection = first.get<rpc::ConnectionId (*)()>("connectionOfCall")();
    const std::lock_guard<std::mutex> lock{mutex};
    ASSERT_EQ(reported.size(), 1U);
    EXPECT_EQ(reported[0].first, firstConnection);
    EXPECT_TRUE(reported[0].second.is(released));
    EXPECT_FALSE(reported[0].second.is(kept));
    EXPECT_TRUE(std::string{reported[0].second.wireName()} == "OnHeld");
    mpcabi::clearLastError();
}

TEST(RpcCallbacks, RegistrationsReachTheLimitWhileReleasesWaitInTheRing)
{
    if constexpr ((rpc::MaxCallbackObjectCount < 2U) || (FillTables > MaxFillTables))
    {
        std::printf(
            "SKIPPED RpcCallbacks.RegistrationsReachTheLimitWhileReleasesWaitInTheRing: needs %zu stub tables\n",
            FillTables);
    }
    else
    {
        mpcabi::test::Gate hookGate;
        rpc::ServerOptions serverOptions{};
        serverOptions.callbackStubs = fillStubSets(FillTableIndexes{});
        serverOptions.onCallbackReleased = [&hookGate](rpc::ConnectionId, const rpc::ReleasedCallback&)
        { static_cast<void>(hookGate.pass()); };
        const CallbackServer server{"cbfull", serverOptions};
        rpc::Client client = rpc::connect(server.endpoint.c_str());
        const auto handler = [](rpc::CallbackCall&, FillToken<0U>) {};
        const OnFill<0U> first = client.registerCallback<OnFill<0U>>("OnFill0", handler);
        const OnFill<0U> second = client.registerCallback<OnFill<0U>>("OnFill0", handler);
        // Registration i takes a stub of table i / FillStubsPerTable.
        for (std::size_t index = 2U; index < rpc::MaxCallbackObjectCount; ++index)
        {
            RegisterFill[index / FillStubsPerTable](client);
        }
        bool held = false;
        mpcabi::test::Thrown last{};
        mpcabi::test::Thrown beyond{};
        {
            const mpcabi::test::OpenOnExit openOnExit{hookGate};
            // The hook of the first release holds the watcher of the connection, so the second release waits in the
            // ring with its stub bound: the server holds one registration more than the client counts.
            client.unregisterCallback(first);
            held = hookGate.waitForArrivals(1, std::chrono::seconds{5});
            client.unregisterCallback(second);
            RegisterFill[rpc::MaxCallbackObjectCount / FillStubsPerTable](client);
            last =
                thrownBy([&client] { RegisterFill[(rpc::MaxCallbackObjectCount + 1U) / FillStubsPerTable](client); });
            beyond = thrownBy([&client] { RegisterFill[0U](client); });
        }
        EXPECT_TRUE(held);
        mpcabi::test::expectNothingThrown(last, "the registration that reaches the client's limit");
        expectFailure(beyond, ThrewRpcError, LastErrorCode::Exhausted, {"MPCABI_MAX_CALLBACK_OBJECT_COUNT"},
                      "a registration beyond the client's limit");
        EXPECT_EQ(client.stats().registrations, rpc::MaxCallbackObjectCount);
        mpcabi::test::expectWithin([&server]
                                   { return server.server.stats().stubEntries == rpc::MaxCallbackObjectCount; },
                                   std::chrono::seconds{5}, "the server freeing both unregistered stubs");
        mpcabi::clearLastError();
    }
}

TEST(RpcCallbacks, GuardSurvivesMovingItsClientAndReleasesOnReset)
{
    const CallbackServer server{"cbguard"};
    std::vector<rpc::Client> clients;
    clients.push_back(rpc::connect(server.endpoint.c_str()));
    rpc::CallbackGuard<OnGuarded> guard = clients[0].registerCallbackWithGuard<OnGuarded>(
        "OnGuarded", [](rpc::CallbackCall&, const GuardToken token) { return token.value + 1; });
    const OnGuarded stub = guard.get();
    // Growth moves the Client to new storage; the guard refers to its connection.
    const std::size_t capacity = clients.capacity();
    while (clients.capacity() == capacity)
    {
        clients.emplace_back();
    }
    const auto fire = clients[0].get<std::int32_t (*)(OnGuarded, GuardToken)>("fireGuarded");
    EXPECT_EQ(fire(stub, GuardToken{41}), 42);
    guard.reset();
    EXPECT_TRUE(guard.get() == nullptr);
    EXPECT_EQ(clients[0].stats().registrations, 0U);
    mpcabi::test::expectWithin([&server] { return server.server.stats().stubEntries == 0U; }, std::chrono::seconds{5},
                               "the server freeing the stub of the reset guard");
    expectFailure(thrownBy([fire, stub] { static_cast<void>(fire(stub, GuardToken{0})); }), ThrewRpcError,
                  LastErrorCode::InvalidArgument, {"not registered"}, "a call that passes the unregistered stub");
    mpcabi::clearLastError();
}

TEST(RpcCallbacks, GuardOutlivingItsClientResetsAsANoOp)
{
    const CallbackServer server{"cbguardlate"};
    rpc::CallbackGuard<OnGuarded> guard;
    {
        rpc::Client client = rpc::connect(server.endpoint.c_str());
        guard = client.registerCallbackWithGuard<OnGuarded>("OnGuarded", [](rpc::CallbackCall&, const GuardToken token)
                                                            { return token.value; });
    }
    EXPECT_TRUE(guard.get() != nullptr);
    guard.reset();
    EXPECT_TRUE(guard.get() == nullptr);
    mpcabi::test::expectWithin([&server] { return server.server.stats().stubEntries == 0U; }, std::chrono::seconds{5},
                               "the server freeing the stub of the closed connection");
}

TEST(RpcCallbacks, HandlerWhoseDestructionResetsAnotherGuardDoesNotDeadlock)
{
    const CallbackServer server{"cbguardnest"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    rpc::CallbackGuard<OnGuarded> inner = client.registerCallbackWithGuard<OnGuarded>(
        "OnGuarded", [](rpc::CallbackCall&, const GuardToken token) { return token.value; });
    // The outer handler owns the inner guard: destroying the handler ends the inner registration.
    rpc::CallbackGuard<OnGuarded> outer = client.registerCallbackWithGuard<OnGuarded>(
        "OnGuarded", [held = std::move(inner)](rpc::CallbackCall&, const GuardToken token)
        { return token.value + ((held.get() != nullptr) ? 1 : 0); });
    EXPECT_EQ(client.stats().registrations, 2U);
    EXPECT_EQ(client.get<std::int32_t (*)(OnGuarded, GuardToken)>("fireGuarded")(outer.get(), GuardToken{1}), 2);
    outer.reset();
    EXPECT_EQ(client.stats().registrations, 0U);
    mpcabi::test::expectWithin([&server] { return server.server.stats().stubEntries == 0U; }, std::chrono::seconds{5},
                               "the server freeing both stubs");
}

TEST(RpcCallbacks, RegisteringWhileAnotherThreadsHandlerRegistersDoesNotDeadlock)
{
    const CallbackServer server{"cbnested"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    mpcabi::test::Gate inHandler;
    const OnNest nest = client.registerCallback<OnNest>("OnNest",
                                                        [&client, &inHandler](rpc::CallbackCall&, const NestToken token)
                                                        {
                                                            // Nested in a call of thread B: a registration, and its end
                                                            // once thread A registered.
                                                            rpc::CallbackGuard<OnInner> inner =
                                                                client.registerCallbackWithGuard<OnInner>(
                                                                    "OnInner", [](rpc::CallbackCall&, InnerToken) {});
                                                            static_cast<void>(inHandler.pass());
                                                            inner.reset();
                                                            return token.value;
                                                        });
    const auto fire = client.get<std::int32_t (*)(OnNest, NestToken)>("fireNest");
    std::int32_t fired = 0;
    bool arrived = false;
    rpc::CallbackGuard<OnGuarded> registered;
    {
        mpcabi::test::ThreadGroup group;
        const mpcabi::test::OpenOnExit openOnExit{inHandler};
        group.spawn([fire, nest, &fired] { fired = fire(nest, NestToken{7}); });
        arrived = inHandler.waitForArrivals(1, std::chrono::seconds{5});
        registered = client.registerCallbackWithGuard<OnGuarded>(
            "OnGuarded", [](rpc::CallbackCall&, const GuardToken token) { return token.value; });
        inHandler.open();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE(arrived);
    EXPECT_EQ(fired, 7);
    EXPECT_TRUE(registered.get() != nullptr);
    EXPECT_EQ(client.stats().registrations, 2U);
}

TEST(RpcCallbacks, TwoThreadsRegisterTwoNewTypesAtOnce)
{
    const CallbackServer server{"cbtypes"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    std::int32_t east = 0;
    std::int32_t west = 0;
    {
        mpcabi::test::ThreadGroup group;
        mpcabi::test::StartBarrier start{2U};
        group.spawn(
            [&client, &start, &east]
            {
                start.arriveAndWait();
                const OnEast callback = client.registerCallback<OnEast>(
                    "OnEast", [](rpc::CallbackCall&, const EastToken token) { return token.value + 1; });
                east = client.get<std::int32_t (*)(OnEast, EastToken)>("fireEast")(callback, EastToken{1});
            });
        group.spawn(
            [&client, &start, &west]
            {
                start.arriveAndWait();
                const OnWest callback = client.registerCallback<OnWest>(
                    "OnWest", [](rpc::CallbackCall&, const WestToken token) { return token.value + 2; });
                west = client.get<std::int32_t (*)(OnWest, WestToken)>("fireWest")(callback, WestToken{1});
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(east, 2);
    EXPECT_EQ(west, 3);
    EXPECT_EQ(client.stats().registrations, 2U);
}

TEST(RpcCallbacks, LargestSetGivesTheCapacity)
{
    gWide.clear();
    // OnWide has 4 stubs in the options and 8 from the init hook of WideToken.
    const CallbackServer server{"cbwide"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto keep = client.get<void (*)(OnWide)>("keepWide");
    for (std::int32_t index = 1; index <= 8; ++index)
    {
        keep(client.registerCallback<OnWide>("OnWide", [index](rpc::CallbackCall&, WideToken) { return index; }));
    }
    const std::vector<OnWide> kept = gWide.all();
    ASSERT_EQ(kept.size(), 8U);
    EXPECT_EQ(fireOnAThread(kept[4], WideToken{0}).result, 5);
    expectFailure(thrownBy(
                      [&client] {
                          static_cast<void>(client.registerCallback<OnWide>("OnWide", [](rpc::CallbackCall&, WideToken)
                                                                            { return 0; }));
                      }),
                  ThrewRpcError, LastErrorCode::Exhausted, {"all 8 stubs"}, "a ninth registration of 8 stubs");
    mpcabi::clearLastError();
}

TEST(RpcCallbacks, SetThatChangesATypeThrowsAtServerConstruction)
{
    const auto serverWith = [](const rpc::CallbackStubs& stubs)
    {
        rpc::ServerOptions serverOptions{};
        serverOptions.callbackStubs = stubs;
        const CallbackServer server{"cbnamed", serverOptions};
    };
    serverWith(rpc::CallbackStubs{rpc::CallbackStubSet<OnNamed, 1U>{"OnNamed"}});
    // The binding outlives its Server: it holds for the life of the process.
    expectFailure(
        thrownBy([&serverWith] { serverWith(rpc::CallbackStubs{rpc::CallbackStubSet<OnNamed, 1U>{"OnRenamed"}}); }),
        ThrewRpcError, LastErrorCode::InvalidArgument, {"\"OnRenamed\"", "\"OnNamed\""},
        "a second name for a callback type");
    expectFailure(
        thrownBy(
            [&serverWith]
            { serverWith(rpc::CallbackStubs{rpc::CallbackStubSet<OnNamed, 1U>{"OnNamed", rpc::CopyCString<0U>{}}}); }),
        ThrewRpcError, LastErrorCode::InvalidArgument, {"CopyCString<0>", "no CopyCString"},
        "another CopyCString list for a callback type");
    expectFailure(
        thrownBy([&serverWith] { serverWith(rpc::CallbackStubs{rpc::CallbackStubSet<OnOther, 1U>{"OnNamed"}}); }),
        ThrewRpcError, LastErrorCode::InvalidArgument, {"\"OnNamed\"", "another C++ type"},
        "a name of another callback type");
    serverWith(rpc::CallbackStubs{rpc::CallbackStubSet<OnNamed, 2U>{"OnNamed"}});
    mpcabi::clearLastError();
}

TEST(RpcCallbacks, ServerThatFailsToStartLeavesItsTypesUnbound)
{
    const auto serverOn = [](const std::string& endpoint, const rpc::CallbackStubs& stubs)
    {
        rpc::ServerOptions serverOptions{};
        serverOptions.callbackStubs = stubs;
        const rpc::Server server{endpoint.c_str(), rpc::FunctionCollection{}, serverOptions};
    };
    const CallbackServer running{"cbunbound"};
    // The endpoint is in use, so the start fails after the set was bound.
    expectFailure(
        thrownBy([&serverOn, &running]
                 { serverOn(running.endpoint, rpc::CallbackStubs{rpc::CallbackStubSet<OnUnbound, 1U>{"OnUnbound"}}); }),
        ThrewRpcError, LastErrorCode::OsError, {"in use"}, "a Server on an endpoint in use");
    // Neither the type nor the name kept that binding.
    serverOn(uniqueEndpoint("cbrebound"), rpc::CallbackStubs{rpc::CallbackStubSet<OnUnbound, 1U>{"OnRebound"}});
    serverOn(uniqueEndpoint("cbrenamed"), rpc::CallbackStubs{rpc::CallbackStubSet<OnUnboundName, 1U>{"OnUnbound"}});
    mpcabi::clearLastError();
}

TEST(RpcCallbacks, OneLambdaRegisteredInALoopGivesRegistrationsOfTheirOwn)
{
    const CallbackServer server{"cbloop"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto counter = [count = 0](rpc::CallbackCall&, CounterToken) mutable { return ++count; };
    std::array<OnCounter, 3U> callbacks{};
    for (OnCounter& callback : callbacks)
    {
        callback = client.registerCallback<OnCounter>("OnCounter", counter);
    }
    EXPECT_TRUE((callbacks[0] != callbacks[1]) && (callbacks[1] != callbacks[2]) && (callbacks[0] != callbacks[2]));
    const auto fire = client.get<std::int32_t (*)(OnCounter)>("fireCounter");
    EXPECT_EQ(fire(callbacks[0]), 1);
    EXPECT_EQ(fire(callbacks[0]), 2);
    EXPECT_EQ(fire(callbacks[1]), 1);
    EXPECT_EQ(fire(callbacks[2]), 1);
}

TEST(RpcCallbacks, PairedLocalFunctionStandsForTheStub)
{
    const CallbackServer server{"cbpaired"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto handler = [](rpc::CallbackCall&, const PairedToken token) { return token.value * 3; };
    const OnPaired stub = client.registerCallback<OnPaired>("OnPaired", &pairedLocal, handler);
    // A call that passes the local function sends the stub, which runs the handler.
    EXPECT_EQ(client.get<std::int32_t (*)(OnPaired, PairedToken)>("firePaired")(&pairedLocal, PairedToken{5}), 15);
    const rpc::ManualCall<std::int32_t> call{client, "firePaired"};
    EXPECT_TRUE(call.resolveCallback(&pairedLocal) == stub);
    EXPECT_TRUE(call.resolveCallback(stub) == stub);
    OnPaired resolved = stub;
    EXPECT_FALSE(call.tryResolveCallback(&unpairedLocal, resolved));
    EXPECT_TRUE(resolved == nullptr);
    expectFailure(
        thrownBy([&client, &handler]
                 { static_cast<void>(client.registerCallback<OnPaired>("OnPaired", &pairedLocal, handler)); }),
        ThrewRpcError, LastErrorCode::InvalidArgument, {"paired"}, "a local function paired twice");
    expectFailure(thrownBy(
                      [&client, &handler] {
                          static_cast<void>(
                              client.registerCallback<OnPaired>("OnPaired", static_cast<OnPaired>(nullptr), handler));
                      }),
                  ThrewRpcError, LastErrorCode::InvalidArgument, {"null"}, "a null local function");
    mpcabi::clearLastError();
}

TEST(RpcCallbacks, CopyBackTraitWorksInACallback)
{
    const CallbackServer server{"cbcopyback"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const OnBuffer callback =
        client.registerCallback<OnBuffer>("OnBuffer",
                                          [](rpc::CallbackCall&, const IntBuffer buffer)
                                          {
                                              for (std::size_t index = 0U; index < buffer.count; ++index)
                                              {
                                                  buffer.data[index] += 10;
                                              }
                                          });
    // 1 + 2 + 3, each raised by 10 in the client.
    EXPECT_EQ(client.get<std::int32_t (*)(OnBuffer)>("fillBuffer")(callback), 36);
}

TEST(RpcCallbacks, CStringsTravelRawUnlessTheSetCopiesThem)
{
    rpc::ServerOptions serverOptions = options();
    serverOptions.stackBytes = 4096U;
    const CallbackServer server{"cbtext", serverOptions};
    rpc::Client client = rpc::connect(server.endpoint.c_str());

    // Without CopyCString the pointer arrives as the server passed it, and nothing reads the unterminated buffer.
    const char* rawText = nullptr;
    bool copyAvailable = true;
    mpcabi::test::Thrown copyFailure{};
    const OnRawText raw = client.registerCallback<OnRawText>(
        "OnRawText",
        [&rawText, &copyAvailable, &copyFailure](rpc::CallbackCall& call, const char* const text, RawTag)
        {
            rawText = call.raw(text);
            copyAvailable = call.isRemoteCopyAvailable(text);
            copyFailure = thrownBy([&call, text] { static_cast<void>(call.copyCString(text)); });
            return 1;
        });
    EXPECT_EQ(client.get<std::int32_t (*)(OnRawText)>("fireRaw")(raw), 1);
    EXPECT_TRUE(rawText == gUnterminated);
    EXPECT_FALSE(copyAvailable);
    expectFailure(copyFailure, ThrewRpcError, LastErrorCode::InvalidArgument, {"CopyCString"},
                  "copyCString() without a copy");

    // With CopyCString<0> the handler reads the server's string from its copy.
    std::string copied;
    const OnCopiedText copying =
        client.registerCallback<OnCopiedText>("OnCopiedText",
                                              [&copied](rpc::CallbackCall& call, const char* const text, CopiedTag)
                                              {
                                                  copied = call.copyCString(text);
                                                  return static_cast<std::int32_t>(copied.size());
                                              });
    const auto fireCopied = client.get<Outcome (*)(OnCopiedText, std::uint32_t)>("fireCopied");
    EXPECT_EQ(fireCopied(copying, 100U).result, 100);
    EXPECT_TRUE(copied == std::string(100U, 'x'));
    // A string larger than the stack has no room: the stub returns the policy value with Exhausted.
    const Outcome tooLarge = fireCopied(copying, 5000U);
    EXPECT_EQ(tooLarge.result, -1);
    EXPECT_EQ(tooLarge.code, static_cast<std::int32_t>(LastErrorCode::Exhausted));
    mpcabi::clearLastError();
}

TEST(RpcCallbacks, ResolveChecksTheHeapAndRawChecksNothing)
{
    const CallbackServer server{"cbresolve"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const InsideHeapOwner owner{};
    std::vector<std::string> failures;
    const OnBlock callback = client.registerCallback<OnBlock>(
        "OnBlock",
        [&owner, &failures](rpc::CallbackCall& call, const std::int32_t* const pointer, BlockTag)
        {
            const std::int32_t* resolved = nullptr;
            if (!call.tryResolve(pointer, owner, resolved))
            {
                failures.push_back(
                    thrownBy([&call, &owner, pointer] { static_cast<void>(call.resolve(pointer, owner)); }).message);
                return -*call.raw(pointer);
            }
            if ((call.resolve(pointer, owner.shared) != pointer) || (resolved != pointer))
            {
                failures.emplace_back("resolve() changed the pointer");
            }
            return *resolved;
        });
    const auto fire = client.get<std::int32_t (*)(OnBlock, std::int32_t)>("fireBlock");
    EXPECT_EQ(fire(callback, 2), 30);
    // raw() vouches for the pointer outside the heap; in this test it is valid here.
    EXPECT_EQ(fire(callback, -1), -99);
    ASSERT_EQ(failures.size(), 1U);
    EXPECT_TRUE(failures[0].find("outside") != std::string::npos);
    mpcabi::clearLastError();
}

TEST(RpcCallbacks, OnDisconnectReportsTheConnectionsPointers)
{
    gLeft.clear();
    gRight.clear();
    std::mutex mutex;
    std::vector<std::string> names;
    std::size_t lefts = 0U;
    std::size_t rights = 0U;
    std::size_t mixed = 0U;
    rpc::ServerOptions serverOptions = options();
    serverOptions.onDisconnect = [&mutex, &names, &lefts, &rights, &mixed](rpc::ConnectionId,
                                                                           const rpc::ReleasedCallback* const released,
                                                                           const std::size_t count)
    {
        const std::lock_guard<std::mutex> lock{mutex};
        for (std::size_t index = 0U; index < count; ++index)
        {
            names.emplace_back(released[index].wireName());
            for (const OnLeft left : gLeft.all())
            {
                lefts += released[index].is(left) ? 1U : 0U;
            }
            for (const OnRight right : gRight.all())
            {
                rights += released[index].is(right) ? 1U : 0U;
            }
            // A pointer of another type is none of them, whatever its bytes. GCC accepts a cast between function
            // types through void (*)() only.
            const auto other = reinterpret_cast<OnRight>(reinterpret_cast<void (*)()>(gLeft.all()[0]));
            mixed += released[index].is(other) ? 1U : 0U;
        }
    };
    CallbackServer server{"cbreleased", serverOptions};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const auto keep = client.get<void (*)(OnLeft, OnRight)>("keepSides");
    const auto left = [](rpc::CallbackCall&, LeftToken) {};
    keep(client.registerCallback<OnLeft>("OnLeft", left), nullptr);
    keep(client.registerCallback<OnLeft>("OnLeft", left), nullptr);
    keep(nullptr, client.registerCallback<OnRight>("OnRight", [](rpc::CallbackCall&, RightToken) {}));
    EXPECT_EQ(client.stats().registrations, 3U);
    EXPECT_EQ(server.server.stats().stubEntries, 3U);
    client.close();
    server.server.requestStop();
    server.server.run();
    const std::lock_guard<std::mutex> lock{mutex};
    ASSERT_EQ(names.size(), 3U);
    EXPECT_EQ(lefts, 2U);
    EXPECT_EQ(rights, 1U);
    EXPECT_EQ(mixed, 0U);
    EXPECT_EQ(std::count(names.begin(), names.end(), std::string{"OnLeft"}), 2);
    EXPECT_EQ(server.server.stats().stubEntries, 0U);
}
