#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <mpcabi/rpc.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/channel.hpp>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
    struct IntBuffer
    {
        int* data;
        std::size_t count;
    };

    using Callback = int (*)(int);
    using TextCallback = int (*)(const char*);
    using EmitText = int (*)(TextCallback);
    using GuardedCallback = int (*)(long);
    using GuardedNestedFunction = int (*)(int, GuardedCallback);

    using ManualCountText = int (*)(const char* text, int suffix);
    using ManualSumInts = int (*)(const int* values, std::size_t count);
    using ManualFillInts = std::size_t (*)(int* values, std::size_t count);

    static_assert(
        std::is_same<decltype(std::declval<mpcabi::SharedChannel&>().send(
                         mpcabi::ChannelSide::Client, std::declval<const mpcabi::WireMessage&>())),
                     void>::value,
        "SharedChannel::send must remain a blocking void operation; use trySend for non-blocking attempts");
    static_assert(
        std::is_same<decltype(std::declval<mpcabi::SharedChannel&>().receive(
                         mpcabi::ChannelSide::Client, std::declval<mpcabi::WireMessage&>())),
                     void>::value,
        "SharedChannel::receive must remain a blocking void operation; use tryReceive for polling");

    static_assert(!std::is_constructible<mpcabi::Remote, const char*, mpcabi::UseTypes<>,
                                          mpcabi::StackBytes>::value,
                  "client Remote construction must not accept a client-selected stack size");
    static_assert(!std::is_constructible<mpcabi::Remote, const char*, mpcabi::UseTypes<>,
                                          mpcabi::StackBytes, mpcabi::QueueCapacity>::value,
                  "client Remote construction must not accept client-selected shared-memory sizes");
    static_assert(!std::is_constructible<mpcabi::ClientConnector, const char*, std::size_t>::value,
                  "client connector must not accept a client-selected queue capacity");

    extern "C" int countManualStackText(mpcabi::RemoteStackAddress<char> text, int suffix)
    {
        const char* const data = mpcabi::currentStackPointer(text);
        return static_cast<int>(std::strlen(data)) + suffix;
    }

    extern "C" int sumManualStackInts(mpcabi::RemoteStackAddress<int> values)
    {
        int* const data = mpcabi::currentStackPointer(values);
        int total = 0;
        for (std::size_t index = 0U; index < values.count(); ++index)
        {
            total += data[index];
        }
        return total;
    }

    extern "C" std::size_t fillManualStackInts(mpcabi::RemoteStackAddress<int> values)
    {
        int* const data = mpcabi::currentStackPointer(values);
        for (std::size_t index = 0U; index < values.count(); ++index)
        {
            data[index] = static_cast<int>(index * 11U);
        }
        return values.count();
    }

    extern "C" int addOne(int value)
    {
        return value + 1;
    }

    extern "C" int mutate(IntBuffer buffer)
    {
        for (std::size_t index = 0U; index < buffer.count; ++index)
        {
            buffer.data[index] += 10;
        }
        return static_cast<int>(buffer.count);
    }

    extern "C" int callCallback(int value, Callback callback)
    {
        return callback(value + 1) + 1;
    }

    extern "C" int isServerLocalText(const char* text) noexcept
    {
        return (std::strcmp(text, "server-local text") == 0) ? 1 : 0;
    }

    extern "C" int emitText(TextCallback callback)
    {
        return callback("server-local text");
    }

    extern "C" int callGuardedCallback(int value, GuardedCallback callback)
    {
        return callback(static_cast<long>(value) + 1L) + 1;
    }

    extern "C" int nestedServer(int value, Callback callback)
    {
        return callback(value + 1) + 1;
    }

    extern "C" int nestedGuardedServer(int value, GuardedCallback callback)
    {
        return callback(static_cast<long>(value) + 1L) + 1;
    }

    struct MultiLevelCallback final
    {
        mpcabi::Rpc::Remote* remote;
        decltype(&nestedServer) nestedRemote;
        int remainingDepth;

        int operator()(mpcabi::CallbackCall& call, const int value) const
        {
            static_cast<void>(call);
            if (remainingDepth == 0)
            {
                return value + 1;
            }
            auto callback = remote->registerCallbackWithGuard<Callback>(
                "Callback", MultiLevelCallback{remote, nestedRemote, remainingDepth - 1});
            return nestedRemote(value + 1, callback.get()) + 1;
        }
    };

    class ServerThreadGuard final
    {
      public:
        explicit ServerThreadGuard(mpcabi::Server& server) : server_{server}, thread_{[this]() { server_.run(); }} {}

        ~ServerThreadGuard()
        {
            server_.requestStop();
            if (thread_.joinable())
            {
                thread_.join();
            }
        }

        ServerThreadGuard(const ServerThreadGuard&) = delete;
        ServerThreadGuard& operator=(const ServerThreadGuard&) = delete;

      private:
        mpcabi::Server& server_;
        std::thread thread_;
    };

    std::string endpointName(const char* const suffix)
    {
        return std::string{"mpcabi_test_"} + suffix + "_" +
               std::to_string(
                   static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    }

    void copyArgumentStackForTest(const mpcabi::SharedStack& stack, mpcabi::WireMessage& message)
    {
        message.argumentBytes = stack.used();
        message.argumentTopBytes = stack.topBytes();
        message.argumentBottomOffset = stack.bottomOffset();
        if (message.argumentTopBytes > 0U)
        {
            std::memcpy(message.argumentStack.data(), stack.data(), message.argumentTopBytes);
        }
        if (message.argumentBottomOffset < stack.capacity())
        {
            std::memcpy(message.argumentStack.data() + message.argumentBottomOffset,
                        stack.data() + message.argumentBottomOffset, stack.capacity() - message.argumentBottomOffset);
        }
    }
} // namespace

namespace mpcabi
{
    template <>
    struct IpcTypeTraits<IntBuffer>
    {
        static constexpr TransferKind Kind = TransferKind::Custom;

        struct Adapter
        {
            /// Writes a mutable integer buffer and registers copy-back.
            static void writeArgument(CallWriter& writer, const IntBuffer& value)
            {
                const StackBlock block = writer.pushArray(value.data, value.count);
                writer.write(block.offset());
                writer.write(value.count);
                writer.copyBackOnReturn(value.data, block, value.count);
            }

            /// Reads a mutable integer buffer pointing into the stack.
            static IntBuffer readArgument(CallReader& reader)
            {
                const StackOffset offset = reader.read<StackOffset>();
                const std::size_t count = reader.read<std::size_t>();
                return IntBuffer{reader.pointer<int>(offset, count), count};
            }
        };
    };

} // namespace mpcabi

TEST(RpcFunctionCollection, BindRejectsNullInputsWithStrongGuarantee)
{
    using Rpc = mpcabi::Rpc;
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    EXPECT_THROW(collection.bind<decltype(&addOne)>(nullptr, &addOne), mpcabi::RpcError);
    EXPECT_THROW(collection.bind("addOne", static_cast<decltype(&addOne)>(nullptr)), mpcabi::RpcError);
    collection.bind("addOne", &addOne);
}

TEST(RpcFunctionCollection, BindRejectsDuplicateNames)
{
    using Rpc = mpcabi::Rpc;
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("addOne", &addOne);
    EXPECT_THROW(collection.bind("addOne", &addOne), mpcabi::RpcError);
}

TEST(Rpc, ServerConstructorReportsListenerCreationFailure)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("listener_conflict");
    mpcabi::Listener existingListener{endpoint.c_str(), mpcabi::DefaultQueueMessageCount};
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("addOne", &addOne);
    EXPECT_THROW((Rpc::Server{endpoint.c_str(), collection, mpcabi::StackBytes{8192U}}), mpcabi::os::Error);
}

TEST(Rpc, CallsValueFunction)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("value");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("addOne", &addOne);
    Rpc::Server server{endpoint.c_str(), collection, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto addOneRemote = remote.get<decltype(&addOne)>("addOne");
    EXPECT_EQ(addOneRemote(41), 42);
}

TEST(Rpc, ClientUsesServerAdvertisedStackBytes)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("server_stack_bytes");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("addOne", &addOne);
    Rpc::Server server{endpoint.c_str(), collection, mpcabi::StackBytes{512U}};

    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto addOneRemote = remote.get<decltype(&addOne)>("addOne");

    EXPECT_EQ(addOneRemote(41), 42);
}

TEST(Rpc, ServerDefaultsUseExpectedSessionSizing)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("server_default_sizing");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("addOne", &addOne);
    Rpc::Server server{endpoint.c_str(), collection};

    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto addOneRemote = remote.get<decltype(&addOne)>("addOne");
    EXPECT_EQ(addOneRemote(41), 42);

    std::shared_ptr<mpcabi::Runtime> serverRuntime = server.runtimeHandle();
    EXPECT_TRUE(serverRuntime != nullptr);
    if (serverRuntime != nullptr)
    {
        EXPECT_EQ(serverRuntime->stackBytes(), mpcabi::DefaultStackBytes);
        EXPECT_EQ(serverRuntime->queueCapacity(), mpcabi::DefaultServerQueueCapacity);
        EXPECT_EQ(serverRuntime->queueCapacity(), 16U);
    }
}

TEST(Rpc, ClientConnectorUsesServerAdvertisedSessionSizing)
{
    const std::string endpoint = endpointName("server_session_sizing");
    mpcabi::Listener listener{endpoint.c_str(), 7U, 1024U};

    std::atomic<std::size_t> clientQueueCapacity{0U};
    std::atomic<std::size_t> clientStackBytes{0U};
    std::atomic<bool> clientConnected{false};
    std::thread client{[&]() {
        mpcabi::ClientConnector connector{endpoint.c_str(),
                                          mpcabi::HandshakeTimeout{std::chrono::milliseconds{1000}}};
        static_cast<void>(connector.connect());
        clientQueueCapacity.store(connector.queueCapacity(), std::memory_order_release);
        clientStackBytes.store(connector.stackBytes(), std::memory_order_release);
        clientConnected.store(true, std::memory_order_release);
    }};

    mpcabi::AcceptedSession session{};
    EXPECT_TRUE(listener.accept(session));
    EXPECT_EQ(session.queueCapacity, 7U);
    EXPECT_EQ(session.stackBytes, 1024U);
    listener.completeAccept(session);
    client.join();

    EXPECT_TRUE(clientConnected.load(std::memory_order_acquire));
    EXPECT_EQ(clientQueueCapacity.load(std::memory_order_acquire), 7U);
    EXPECT_EQ(clientStackBytes.load(std::memory_order_acquire), 1024U);
}


TEST(Rpc, ServerRuntimeHandleKeepsRuntimeAliveAfterSessionReap)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("runtime_handle_lifetime");
    std::shared_ptr<mpcabi::Runtime> runtimeHandle{};
    {
        Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
        collection.bind("addOne", &addOne);
        Rpc::Server server{endpoint.c_str(), collection, mpcabi::StackBytes{8192U}};
        Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
        auto addOneRemote = remote.get<decltype(&addOne)>("addOne");
        EXPECT_EQ(addOneRemote(3), 4);

        runtimeHandle = server.runtimeHandle();
        EXPECT_TRUE(runtimeHandle != nullptr);
        EXPECT_EQ(static_cast<int>(runtimeHandle->side()), static_cast<int>(mpcabi::ChannelSide::Server));
        EXPECT_EQ(runtimeHandle->stackBytes(), 8192U);
    }

    EXPECT_TRUE(runtimeHandle != nullptr);
    EXPECT_EQ(static_cast<int>(runtimeHandle->side()), static_cast<int>(mpcabi::ChannelSide::Server));
    EXPECT_EQ(runtimeHandle->stackBytes(), 8192U);
}

TEST(Rpc, ReapsCleanlyDisconnectedDynamicSessionThreads)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("sequential_reap");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("addOne", &addOne);
    Rpc::Server server{endpoint.c_str(), collection, mpcabi::StackBytes{8192U}};

    for (std::size_t index = 0U; index < 80U; ++index)
    {
        Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
        auto addOneRemote = remote.get<decltype(&addOne)>("addOne");
        EXPECT_EQ(addOneRemote(static_cast<int>(index)), static_cast<int>(index + 1U));
    }
}


TEST(Rpc, AllowsConcurrentCallsFromOneRemote)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("concurrent_remote_calls");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("addOne", &addOne);
    Rpc::Server server{endpoint.c_str(), collection, mpcabi::StackBytes{8192U}, mpcabi::QueueCapacity{8U}};
    Rpc::Remote remote = Rpc::connect(
        endpoint.c_str(),
        mpcabi::UseTypes<>{});
    auto addOneRemote = remote.get<decltype(&addOne)>("addOne");

    std::atomic<int> failures{0};
    std::vector<std::thread> threads{};
    for (int threadIndex = 0; threadIndex < 4; ++threadIndex)
    {
        threads.emplace_back(
            [addOneRemote, threadIndex, &failures]()
            {
                for (int callIndex = 0; callIndex < 64; ++callIndex)
                {
                    const int input = (threadIndex * 1000) + callIndex;
                    if (addOneRemote(input) != (input + 1))
                    {
                        failures.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
    }
    for (std::thread& thread : threads)
    {
        thread.join();
    }
    EXPECT_EQ(failures.load(std::memory_order_relaxed), 0);
}

TEST(Rpc, CopiesMutableBufferBack)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("buffer");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<IntBuffer>{}};
    collection.bind("mutate", &mutate);
    Rpc::Server server{endpoint.c_str(), collection, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<IntBuffer>{});
    auto mutateRemote = remote.get<decltype(&mutate)>("mutate");
    int values[3] = {1, 2, 3};
    IntBuffer buffer{values, 3U};
    EXPECT_EQ(mutateRemote(buffer), 3);
    EXPECT_EQ(values[0], 11);
    EXPECT_EQ(values[1], 12);
    EXPECT_EQ(values[2], 13);
}

TEST(Rpc, InvokesMaterializedCallback)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("callback");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("callCallback", &callCallback);
    mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<Callback, 2U>{"Callback"}};
    Rpc::Server server{endpoint.c_str(), collection, callbackStubs, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto callRemote = remote.get<decltype(&callCallback)>("callCallback");
    auto callback = remote.registerCallbackWithGuard<Callback>("Callback",
                                                               [](mpcabi::CallbackCall& call, const int value) noexcept
                                                               {
                                                                   static_cast<void>(call);
                                                                   return value + 1;
                                                               });
    EXPECT_EQ(callRemote(10, callback.get()), 13);
}

TEST(Rpc, ConvertsRegisteredLocalFunctionPointerPairOnTypedCall)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("callback_pair_typed");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("emitText", &emitText);
    mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<TextCallback, 2U>{"TextCallback"}};
    Rpc::Server server{endpoint.c_str(), collection, callbackStubs, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto emitRemote = remote.get<EmitText>("emitText");

    auto callback = remote.registerCallbackWithGuard(
        "TextCallback",
        &isServerLocalText,
        [](mpcabi::CallbackCall& call, const char* text) noexcept -> int
        {
            const char* const localText = call.resolveNullTerminated(text);
            return isServerLocalText(localText);
        });

    EXPECT_TRUE(callback.get() != nullptr);
    EXPECT_EQ(emitRemote(&isServerLocalText), 1);
}

TEST(Rpc, ConvertsRegisteredLocalFunctionPointerPairOnManualCall)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("callback_pair_manual");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("emitText", &emitText);
    mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<TextCallback, 2U>{"TextCallback"}};
    Rpc::Server server{endpoint.c_str(), collection, callbackStubs, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto emitRemote = remote.getManual<EmitText>(
        "emitText",
        [](mpcabi::ManualCall<int>& call, TextCallback callback)
        {
            TextCallback remoteCallback{};
            EXPECT_TRUE(call.tryResolveCallback(callback, remoteCallback));
            EXPECT_TRUE(remoteCallback != nullptr);
            return call.invoke(call.resolveCallback(callback));
        });

    auto callback = remote.registerCallbackWithGuard(
        "TextCallback",
        &isServerLocalText,
        [](mpcabi::CallbackCall& call, const char* text) noexcept -> int
        {
            const char* const localText = call.resolveNullTerminated(text);
            return isServerLocalText(localText);
        });

    EXPECT_TRUE(callback.get() != nullptr);
    EXPECT_EQ(emitRemote(&isServerLocalText), 1);
}

TEST(Rpc, RejectsUnregisteredFunctionPointerCallbackArgument)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("unregistered_callback_pair");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("emitText", &emitText);
    mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<TextCallback, 1U>{"TextCallback"}};
    Rpc::Server server{endpoint.c_str(), collection, callbackStubs, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto emitRemote = remote.get<EmitText>("emitText");

    EXPECT_THROW(emitRemote(&isServerLocalText), mpcabi::CallbackError);
}

TEST(Rpc, MovedRemoteKeepsCallbackRegistryAlive)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("moved_remote_callback_registry");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("callCallback", &callCallback);
    mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<Callback, 2U>{"Callback"}};
    Rpc::Server server{endpoint.c_str(), collection, callbackStubs, mpcabi::StackBytes{8192U}};
    Rpc::Remote original = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    Rpc::Remote remote{std::move(original)};
    auto callRemote = remote.get<decltype(&callCallback)>("callCallback");
    auto callback = remote.registerCallbackWithGuard<Callback>("Callback",
                                                               [](mpcabi::CallbackCall& call, const int value) noexcept
                                                               {
                                                                   static_cast<void>(call);
                                                                   return value + 1;
                                                               });
    EXPECT_EQ(callRemote(10, callback.get()), 13);
}

TEST(Rpc, ReusesCallbackSlotForSameLvalueCallableGuarded)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("callback_reuse_guarded");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("callCallback", &callCallback);
    mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<Callback, 1U>{"Callback"}};
    Rpc::Server server{endpoint.c_str(), collection, callbackStubs, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto callRemote = remote.get<decltype(&callCallback)>("callCallback");

    int callCount = 0;
    auto handler = [&callCount](mpcabi::CallbackCall& call, const int value) noexcept
    {
        static_cast<void>(call);
        ++callCount;
        return value + 1;
    };

    auto first = remote.registerCallbackWithGuard<Callback>("Callback", handler);
    auto second = remote.registerCallbackWithGuard<Callback>("Callback", handler);

    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(first.get()), reinterpret_cast<std::uintptr_t>(second.get()));
    EXPECT_EQ(callRemote(10, first.get()), 13);
    EXPECT_EQ(callRemote(20, second.get()), 23);
    EXPECT_EQ(callCount, 2);

    first.reset();
    EXPECT_EQ(callRemote(30, second.get()), 33);
    EXPECT_EQ(callCount, 3);

    second.reset();
    auto third = remote.registerCallbackWithGuard<Callback>("Callback", handler);
    EXPECT_EQ(callRemote(40, third.get()), 43);
    EXPECT_EQ(callCount, 4);
}

TEST(Rpc, ReusesCallbackSlotForSameLvalueCallableUnguarded)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("callback_reuse_unguarded");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("callCallback", &callCallback);
    mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<Callback, 1U>{"Callback"}};
    Rpc::Server server{endpoint.c_str(), collection, callbackStubs, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto callRemote = remote.get<decltype(&callCallback)>("callCallback");

    int callCount = 0;
    auto handler = [&callCount](mpcabi::CallbackCall& call, const int value) noexcept
    {
        static_cast<void>(call);
        ++callCount;
        return value + 1;
    };

    const Callback first = remote.registerCallback<Callback>("Callback", handler);
    const Callback second = remote.registerCallback<Callback>("Callback", handler);

    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(first), reinterpret_cast<std::uintptr_t>(second));
    remote.unregisterCallback(first);
    EXPECT_EQ(callRemote(50, second), 53);
    EXPECT_EQ(callCount, 1);

    remote.unregisterCallback(second);
    const Callback third = remote.registerCallback<Callback>("Callback", handler);
    EXPECT_EQ(callRemote(60, third), 63);
    EXPECT_EQ(callCount, 2);
    remote.unregisterCallback(third);
}

TEST(Rpc, StressesCallbackRegistrationAndReuse)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("callback_stress");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("callCallback", &callCallback);
    mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<Callback, 4U>{"Callback"}};
    Rpc::Server server{endpoint.c_str(), collection, callbackStubs, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto callRemote = remote.get<decltype(&callCallback)>("callCallback");

    int callCount = 0;
    for (int index = 0; index < 128; ++index)
    {
        auto callback = remote.registerCallbackWithGuard<Callback>(
            "Callback",
            [&callCount, index](mpcabi::CallbackCall& call, const int value) noexcept
            {
                static_cast<void>(call);
                ++callCount;
                return value + index;
            });
        EXPECT_EQ(callRemote(1, callback.get()), index + 3);
    }
    EXPECT_EQ(callCount, 128);
}

TEST(Rpc, RegistersGuardedCallbackWithMaterializedRemoteStub)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("guarded_callback");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("callGuardedCallback", &callGuardedCallback);
    mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<GuardedCallback, 2U>{"GuardedCallback"}};
    Rpc::Server server{endpoint.c_str(), collection, callbackStubs, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto callRemote = remote.get<decltype(&callGuardedCallback)>("callGuardedCallback");
    auto callback =
        remote.registerCallbackWithGuard<GuardedCallback>("GuardedCallback",
                                                          [](mpcabi::CallbackCall& call, const long value) noexcept
                                                          {
                                                              static_cast<void>(call);
                                                              return static_cast<int>(value + 1);
                                                          });
    EXPECT_EQ(callRemote(10, callback.get()), 13);
}

TEST(Rpc, DispatchesNestedReentrantMaterializedCallbackAndCall)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("nested_guarded");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("callGuardedCallback", &callGuardedCallback);
    collection.bind("nestedGuardedServer", &nestedGuardedServer);
    mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<GuardedCallback, 4U>{"GuardedCallback"}};
    Rpc::Server server{endpoint.c_str(), collection, callbackStubs, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto callRemote = remote.get<decltype(&callGuardedCallback)>("callGuardedCallback");
    auto nestedRemote = remote.get<GuardedNestedFunction, 1U>("nestedGuardedServer");
    auto callback = remote.registerCallbackWithGuard<GuardedCallback>(
        "GuardedCallback",
        [&remote, &nestedRemote](mpcabi::CallbackCall& call, const long value) noexcept
        {
            static_cast<void>(call);
            auto nestedCallback = remote.registerCallbackWithGuard<GuardedCallback>(
                "GuardedCallback",
                [](mpcabi::CallbackCall& nestedCall, const long nestedValue) noexcept
                {
                    static_cast<void>(nestedCall);
                    return static_cast<int>(nestedValue + 1);
                });
            return nestedRemote(static_cast<int>(value + 1), nestedCallback.get()) + 1;
        });
    EXPECT_EQ(callRemote(1, callback.get()), 8);
}

TEST(Rpc, RepeatsNestedRpcWithoutDeadlock)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("nested_repeat");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("nestedServer", &nestedServer);
    mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<Callback, 4U>{"Callback"}};
    Rpc::Server server{endpoint.c_str(), collection, callbackStubs, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto nestedRemote = remote.get<decltype(&nestedServer)>("nestedServer");
    auto reentrantRemote = remote.get<decltype(&nestedServer), 1U>("nestedServer");

    auto callback = remote.registerCallbackWithGuard<Callback>(
        "Callback",
        [&remote, &reentrantRemote](mpcabi::CallbackCall& call, const int value) noexcept
        {
            static_cast<void>(call);
            auto nestedCallback = remote.registerCallbackWithGuard<Callback>(
                "Callback",
                [](mpcabi::CallbackCall& nestedCall, const int nestedValue) noexcept
                {
                    static_cast<void>(nestedCall);
                    return nestedValue + 1;
                });
            return reentrantRemote(value + 1, nestedCallback.get()) + 1;
        });

    for (int index = 0; index < 160; ++index)
    {
        EXPECT_EQ(nestedRemote(index, callback.get()), index + 7);
    }
}

TEST(Rpc, DispatchesMultiLevelNestedRpcWithoutDeadlock)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("nested_multilevel");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("nestedServer", &nestedServer);
    mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<Callback, 8U>{"Callback"}};
    Rpc::Server server{endpoint.c_str(), collection, callbackStubs, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto nestedRemote = remote.get<decltype(&nestedServer), 2U>("nestedServer");
    auto reentrantRemote = remote.get<decltype(&nestedServer), 3U>("nestedServer");

    auto callback = remote.registerCallbackWithGuard<Callback>(
        "Callback", MultiLevelCallback{&remote, reentrantRemote, 3});

    EXPECT_EQ(nestedRemote(5, callback.get()), 20);
}

TEST(Rpc, AcceptsTwoClientsOnDedicatedSessions)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("multi");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("addOne", &addOne);
    Rpc::Server server{endpoint.c_str(), collection, mpcabi::StackBytes{8192U}, mpcabi::QueueCapacity{6U}};
    Rpc::Remote remote0 = Rpc::connect(
        endpoint.c_str(),
        mpcabi::UseTypes<>{});
    Rpc::Remote remote1 = Rpc::connect(
        endpoint.c_str(),
        mpcabi::UseTypes<>{});
    auto addOneRemote0 = remote0.get<decltype(&addOne)>("addOne");
    auto addOneRemote1 = remote1.get<decltype(&addOne)>("addOne");
    EXPECT_EQ(addOneRemote0(1), 2);
    EXPECT_EQ(addOneRemote1(41), 42);
}

TEST(Rpc, RejectsQueueCapacityMismatch)
{
    const std::string endpoint = endpointName("capacity_mismatch");
    mpcabi::SharedChannel first{endpoint, 2U, mpcabi::ChannelSide::Server};
    EXPECT_THROW(mpcabi::SharedChannel second(endpoint, 3U, mpcabi::ChannelSide::Client), mpcabi::TransportError);
}

TEST(Rpc, UnknownFunctionReportsFailureToCaller)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("unknown_function");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("addOne", &addOne);
    Rpc::Server server{endpoint.c_str(), collection, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto missingRemote = remote.get<decltype(&addOne)>("missing");
    EXPECT_THROW(missingRemote(1), mpcabi::RpcError);
}

TEST(Rpc, StackOverflowBeforeTransportIsReported)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("small_stack");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<IntBuffer>{}};
    collection.bind("mutate", &mutate);
    Rpc::Server server{endpoint.c_str(), collection, mpcabi::StackBytes{64U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<IntBuffer>{});
    auto mutateRemote = remote.get<decltype(&mutate)>("mutate");
    int values[64] = {};
    IntBuffer buffer{values, 64U};
    EXPECT_THROW(mutateRemote(buffer), mpcabi::StackError);
}

TEST(Rpc, CallbackStubWithoutRuntimeUsesFailurePolicy)
{
    mpcabi::Runtime::setCurrent(nullptr);
    const int result = mpcabi::CallbackStub<Callback, 0U>::call(42);
    EXPECT_EQ(result, 0);
}

TEST(Rpc, ManualCallPushesStackValuesAndPassesRemoteAddresses)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("manual_stack");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("countManualStackText", &countManualStackText);
    collection.bind("sumManualStackInts", &sumManualStackInts);
    collection.bind("fillManualStackInts", &fillManualStackInts);
    Rpc::Server server{endpoint.c_str(), collection, mpcabi::StackBytes{8192U}};
    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});

    auto countText =
        remote.getManual<ManualCountText>("countManualStackText",
                                          [](mpcabi::ManualCall<int>& call, const char* const text, const int suffix)
                                          {
                                              const mpcabi::RemoteStackAddress<char> remoteText =
                                                  call.push(text, std::strlen(text) + 1U);
                                              return call.invoke(remoteText, suffix);
                                          });
    EXPECT_EQ(countText("stack text", 3), 13);

    auto sumInts = remote.getManual<ManualSumInts>(
        "sumManualStackInts",
        [](mpcabi::ManualCall<int>& call, const int* const values, const std::size_t count)
        {
            const mpcabi::RemoteStackAddress<int> remoteValues = call.push(values, count);
            return call.invoke(remoteValues);
        });
    const int values[4] = {1, 2, 3, 4};
    EXPECT_EQ(sumInts(values, 4U), 10);

    auto fillInts = remote.getManual<ManualFillInts>(
        "fillManualStackInts",
        [](mpcabi::ManualCall<std::size_t>& call, int* const output, const std::size_t count)
        {
            const mpcabi::RemoteStackAddress<int> remoteValues = call.pushUninitialized<int>(count);
            const mpcabi::StackBlock block{remoteValues.offset(), sizeof(int) * count};
            call.writer().copyBackOnReturn(output, block, count);
            return call.invoke(remoteValues);
        });
    int output[3] = {101, 102, 103};
    EXPECT_EQ(fillInts(output, 3U), 3U);
    EXPECT_EQ(output[0], 0);
    EXPECT_EQ(output[1], 11);
    EXPECT_EQ(output[2], 22);
}

TEST(Rpc, RejectsChannelProtocolVersionMismatch)
{
    const std::string endpoint = endpointName("protocol_mismatch");
    mpcabi::SharedChannel first{endpoint, 2U, mpcabi::ChannelSide::Server};
    mpcabi::os::SharedMemory memory = mpcabi::os::SharedMemory::openExisting(endpoint, sizeof(mpcabi::ChannelState));
    auto* const state = static_cast<mpcabi::ChannelState*>(memory.data());
    state->protocolVersion.store(mpcabi::ProtocolVersion + 1U, std::memory_order_release);
    EXPECT_THROW(mpcabi::SharedChannel second(endpoint, 2U, mpcabi::ChannelSide::Client), mpcabi::TransportError);
}


TEST(Rpc, RuntimeStopCanBeRequestedConcurrently)
{
    const std::string endpoint = endpointName("runtime_concurrent_stop");
    mpcabi::FunctionCollection collection{mpcabi::UseTypes<>{}};
    mpcabi::Runtime runtime{endpoint, mpcabi::ChannelSide::Server, collection.registry(), 8192U};
    std::thread serverThread{[&runtime, &collection]() { runtime.runServer(collection); }};

    std::vector<std::thread> requestThreads{};
    for (std::size_t threadIndex = 0U; threadIndex < 4U; ++threadIndex)
    {
        requestThreads.emplace_back(
            [&runtime]()
            {
                for (std::size_t requestIndex = 0U; requestIndex < 64U; ++requestIndex)
                {
                    runtime.requestStop();
                }
            });
    }
    for (std::thread& requestThread : requestThreads)
    {
        requestThread.join();
    }
    if (serverThread.joinable())
    {
        serverThread.join();
    }
}

TEST(Rpc, ClosingReplacedFunctionPointerOwnerDoesNotClearNewBinding)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = endpointName("replaced_function_pointer_owner");
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("addOne", &addOne);
    Rpc::Server server{endpoint.c_str(), collection, mpcabi::StackBytes{8192U}};

    Rpc::Remote first = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto firstAddOne = first.get<decltype(&addOne)>("addOne");
    EXPECT_EQ(firstAddOne(1), 2);

    Rpc::Remote second = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    auto secondAddOne = second.get<decltype(&addOne)>("addOne");
    EXPECT_EQ(secondAddOne(10), 11);

    first.close();
    EXPECT_EQ(secondAddOne(41), 42);
}

TEST(Rpc, RejectsMalformedCallbackPointerCopyCount)
{
    const std::string endpoint = endpointName("bad_callback_copy_count");
    mpcabi::TypeRegistry registry{};
    registry.registerCallbackType<TextCallback>("TextCallback");
    mpcabi::Runtime serverRuntime{endpoint, mpcabi::ChannelSide::Server, registry, 8192U};
    const mpcabi::CallbackDescriptor descriptor = serverRuntime.exportCallbackHandler<TextCallback>(
        [](mpcabi::CallbackCall& call, const char* const text)
        {
            return static_cast<int>(std::strlen(call.copyNullTerminatedFromRemote(text)));
        });
    mpcabi::FunctionCollection collection{mpcabi::UseTypes<>{}};
    std::thread serverThread{[&serverRuntime, &collection]() { serverRuntime.runServer(collection); }};

    mpcabi::SharedChannel clientChannel{endpoint, mpcabi::DefaultQueueMessageCount, mpcabi::ChannelSide::Client};
    mpcabi::SharedStack arguments{8192U};
    mpcabi::CallWriter writer{arguments, &serverRuntime};
    const char remoteTextValue[] = "malformed";
    const char* const remoteText = remoteTextValue;
    mpcabi::writeArgument<const char*>(writer, remoteText);

    auto request = std::make_unique<mpcabi::WireMessage>();
    request->header.conversationId = 1U;
    request->header.frameId = 1U;
    request->header.parentFrameId = mpcabi::NoFrame;
    request->header.responseToFrameId = mpcabi::NoFrame;
    request->header.sourceThreadId = 1U;
    request->header.destinationThreadId = 1U;
    request->header.kind = mpcabi::MessageKind::CallbackCall;
    request->callbackTypeId = descriptor.typeId;
    request->callbackObjectId = descriptor.objectId;
    request->callbackPointerCopyCount = mpcabi::MaxCallbackPointerCopyCount + 1U;
    copyArgumentStackForTest(arguments, *request);

    clientChannel.send(mpcabi::ChannelSide::Client, *request);
    auto response = std::make_unique<mpcabi::WireMessage>();
    clientChannel.receive(mpcabi::ChannelSide::Client, *response);
    EXPECT_EQ(static_cast<unsigned>(response->header.kind), static_cast<unsigned>(mpcabi::MessageKind::Failure));
    EXPECT_TRUE(std::string{response->errorText.data()}.find("callback pointer copy count") != std::string::npos);

    serverRuntime.requestStop();
    if (serverThread.joinable())
    {
        serverThread.join();
    }
}

TEST(Rpc, ListenerConnectTimeoutUsesOneTotalDeadline)
{
    const std::string endpoint = endpointName("connect_total_deadline");
    mpcabi::Listener listener{endpoint.c_str(), mpcabi::DefaultQueueMessageCount};
    mpcabi::os::SharedMemory memory =
        mpcabi::os::SharedMemory::openExisting(mpcabi::Listener::listenerName(endpoint.c_str()),
                                               sizeof(mpcabi::ListenerState));
    auto* const state = static_cast<mpcabi::ListenerState*>(memory.data());
    mpcabi::thread::SharedPriorityMutexRef mutex{state->mutex};
    mpcabi::thread::SharedConditionVariableRef acceptedCondition{state->acceptedCondition};
    std::atomic<bool> stop{false};
    std::thread notifier{[&mutex, &acceptedCondition, &stop]()
                         {
                             while (!stop.load(std::memory_order_acquire))
                             {
                                 std::this_thread::sleep_for(std::chrono::milliseconds{10});
                                 mutex.lock();
                                 acceptedCondition.notifyAll();
                                 mutex.unlock();
                             }
                         }};

    mpcabi::ClientConnector connector{endpoint.c_str(), mpcabi::HandshakeTimeout{std::chrono::milliseconds{80}}};
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    bool timedOut = false;
    try
    {
        static_cast<void>(connector.connect());
    }
    catch (const mpcabi::RpcError&)
    {
        timedOut = true;
    }
    const std::chrono::milliseconds elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    stop.store(true, std::memory_order_release);
    notifier.join();

    EXPECT_TRUE(timedOut);
    EXPECT_TRUE(elapsed < std::chrono::milliseconds{250});
}

TEST(Rpc, ListenerStopClosesPendingClientWithoutWaitingForTimeout)
{
    const std::string endpoint = endpointName("stop_pending_client");
    mpcabi::Listener listener{endpoint.c_str(), mpcabi::DefaultQueueMessageCount};
    mpcabi::os::SharedMemory memory =
        mpcabi::os::SharedMemory::openExisting(mpcabi::Listener::listenerName(endpoint.c_str()),
                                               sizeof(mpcabi::ListenerState));
    auto* const state = static_cast<mpcabi::ListenerState*>(memory.data());
    mpcabi::thread::SharedEventRef requestEvent{state->requestEvent};
    std::atomic<bool> failed{false};
    std::atomic<int> elapsedMilliseconds{0};
    std::thread client{[&endpoint, &failed]()
                       {
                           try
                           {
                               mpcabi::ClientConnector connector{
                                   endpoint.c_str(), mpcabi::HandshakeTimeout{std::chrono::milliseconds{1500}}};
                               static_cast<void>(connector.connect());
                           }
                           catch (const mpcabi::RpcError&)
                           {
                               failed.store(true, std::memory_order_release);
                           }
                       }};

    EXPECT_TRUE(requestEvent.waitFor(1000U));
    const std::chrono::steady_clock::time_point stopStart = std::chrono::steady_clock::now();
    mpcabi::Listener::requestStop(endpoint.c_str());
    client.join();
    elapsedMilliseconds.store(
        static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - stopStart)
                            .count()),
        std::memory_order_release);

    EXPECT_TRUE(failed.load(std::memory_order_acquire));
    EXPECT_TRUE(elapsedMilliseconds.load(std::memory_order_acquire) < 500);
}


TEST(RpcTransport, BlockedReceiveWakesWhenPeerCloses)
{
    const std::string endpoint = endpointName("receive_close");
    mpcabi::SharedChannel server{endpoint, 1U, mpcabi::ChannelSide::Server};
    mpcabi::SharedChannel client{endpoint, 1U, mpcabi::ChannelSide::Client};
    std::atomic<bool> sawClosure{false};

    std::thread receiver{[&server, &sawClosure]()
                         {
                             try
                             {
                                 mpcabi::WireMessage message{};
                                 server.receive(mpcabi::ChannelSide::Server, message);
                             }
                             catch (const mpcabi::TransportError&)
                             {
                                 sawClosure.store(true, std::memory_order_release);
                             }
                         }};
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    client.close(mpcabi::ChannelSide::Client);
    receiver.join();
    EXPECT_TRUE(sawClosure.load(std::memory_order_acquire));
}

TEST(RpcTransport, BlockedProducerWakesWhenPeerClosesFullQueue)
{
    const std::string endpoint = endpointName("send_close");
    mpcabi::SharedChannel server{endpoint, 1U, mpcabi::ChannelSide::Server};
    mpcabi::SharedChannel client{endpoint, 1U, mpcabi::ChannelSide::Client};
    mpcabi::WireMessage message{};
    message.header.kind = mpcabi::MessageKind::FunctionCall;
    client.send(mpcabi::ChannelSide::Client, message);

    std::atomic<bool> sawClosure{false};
    std::thread producer{[&client, &message, &sawClosure]()
                         {
                             try
                             {
                                 client.send(mpcabi::ChannelSide::Client, message);
                             }
                             catch (const mpcabi::TransportError&)
                             {
                                 sawClosure.store(true, std::memory_order_release);
                             }
                         }};
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    server.close(mpcabi::ChannelSide::Server);
    producer.join();
    EXPECT_TRUE(sawClosure.load(std::memory_order_acquire));
}

TEST(RpcListener, CancelledCreatingSlotCannotPublishOrphanSession)
{
    const std::string endpoint = endpointName("accept_cancel");
    mpcabi::Listener listener{endpoint.c_str(), 2U, 8192U};
    std::atomic<bool> clientRejected{false};
    std::thread client{[&endpoint, &clientRejected]()
                       {
                           try
                           {
                               mpcabi::ClientConnector connector{endpoint.c_str()};
                               static_cast<void>(connector.connect());
                           }
                           catch (const mpcabi::RpcError&)
                           {
                               clientRejected.store(true, std::memory_order_release);
                           }
                       }};

    mpcabi::AcceptedSession session{};
    EXPECT_TRUE(listener.accept(session));
    mpcabi::Listener::requestStop(endpoint.c_str());
    EXPECT_FALSE(listener.tryCompleteAccept(session));
    client.join();
    EXPECT_TRUE(clientRejected.load(std::memory_order_acquire));
}
