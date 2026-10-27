#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/rpc.hpp>
#include <string>
#include <string_view>
#include <thread>

namespace
{
    struct IntBuffer
    {
        int* data;
        std::size_t count;
    };
} // namespace

namespace mpcabi::rpc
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
                const RemoteStackAddress<int> address = writer.pushArray(value.data, value.count);
                writer.copyBackOnReturn(value.data, address);
                writer.write(address);
            }

            /// Reads a mutable integer buffer pointing into the stack.
            static IntBuffer readArgument(CallReader& reader)
            {
                const auto address = reader.read<RemoteStackAddress<int>>();
                return IntBuffer{reader.pointer(address), address.count()};
            }
        };
    };
} // namespace mpcabi::rpc

namespace
{
    namespace rpc = mpcabi::rpc;

    struct SharedIntPair final
    {
        int* values;
        std::uintptr_t address;
        int first;
        int second;
        int status;
    };

    struct SharedIntPairCheck final
    {
        std::uintptr_t observedAddress;
        int first;
        int second;
        int status;
    };

    using Callback = int (*)(int);
    using NestedFunction = int (*)(int, Callback);
    using TextCallback = int (*)(const char*);
    using CallTextMany = int (*)(TextCallback, int);
    using ManualCountText = int (*)(const char* text, int suffix);

    /// Stubs of each callback type: registrations at once, within MPCABI_MAX_CALLBACK_SLOT_COUNT.
    constexpr std::size_t StubsPerType = (std::min)(rpc::MaxCallbackSlotCount, std::size_t{4U});

    /// The string that callTextCallbackMany() passes; its stub set copies it into each call (CopyCString).
    constexpr const char* ServerText = "server-local callback text";

    std::atomic<bool> gStopRequested{false};
    NestedFunction gNestedRemote = nullptr;
    mpcabi::heap::ServerHeap* gPointerExchangeHeap = nullptr;
    int gCallbackValue = 0;

    std::string pointerExchangeHeapName(const char* const endpoint)
    {
        return std::string{endpoint} + ".pointer.exchange.heap";
    }

    constexpr std::size_t PointerExchangeReservedBytes = 65536U;
    constexpr std::size_t PointerExchangeSegmentBytes = 16384U;
    constexpr std::size_t PointerExchangeMaxSegments = 4U;

    extern "C" int addOne(int value)
    {
        return value + 1;
    }

    extern "C" int countManualStackText(rpc::RemoteStackAddress<char> text, int suffix)
    {
        return static_cast<int>(std::strlen(rpc::currentCString(text))) + suffix;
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

    extern "C" int nestedServer(int value, Callback callback)
    {
        return callback(value + 1) + 1;
    }

    extern "C" int callTextCallbackMany(TextCallback callback, const int count)
    {
        if (callback == nullptr)
        {
            return -100;
        }
        int total = 0;
        for (int index = 0; index < count; ++index)
        {
            total += callback(ServerText);
        }
        return total;
    }

    extern "C" int shutdownServer()
    {
        gStopRequested.store(true, std::memory_order_release);
        return 0;
    }

    /// Exit code of crashServer(), which test_multiprocess.cpp expects.
    constexpr int CrashExitCode = 37;

    /// Ends the server process during the call, as a crash of the library would.
    extern "C" int crashServer(int /*value*/)
    {
        std::_Exit(CrashExitCode);
    }

    extern "C" SharedIntPair allocateServerPair(const int first, const int second)
    {
        if (gPointerExchangeHeap == nullptr)
        {
            return SharedIntPair{nullptr, 0U, 0, 0, 1};
        }

        auto* const values = static_cast<int*>(gPointerExchangeHeap->malloc(sizeof(int) * 2U));
        if (values == nullptr)
        {
            return SharedIntPair{nullptr, 0U, 0, 0, 2};
        }

        values[0] = first;
        values[1] = second;
        return SharedIntPair{values, mpcabi::detail::addressFromPointer(values), values[0], values[1], 0};
    }

    extern "C" SharedIntPairCheck checkAndRewritePair(int* const values, const std::uintptr_t expectedAddress,
                                                      const int expectedFirst, const int expectedSecond,
                                                      const int replacementFirst, const int replacementSecond)
    {
        const std::uintptr_t observedAddress = mpcabi::detail::addressFromPointer(values);
        if ((values == nullptr) || (observedAddress != expectedAddress))
        {
            return SharedIntPairCheck{observedAddress, 0, 0, 1};
        }

        const int first = values[0];
        const int second = values[1];
        if ((first != expectedFirst) || (second != expectedSecond))
        {
            return SharedIntPairCheck{observedAddress, first, second, 2};
        }

        values[0] = replacementFirst;
        values[1] = replacementSecond;
        return SharedIntPairCheck{observedAddress, first, second, 0};
    }

    extern "C" int freeServerPair(int* const values)
    {
        if (gPointerExchangeHeap == nullptr)
        {
            return 1;
        }
        gPointerExchangeHeap->free(values);
        return 0;
    }

    bool expectEqual(const int actual, const int expected, const char* const label)
    {
        if (actual != expected)
        {
            std::cerr << label << " expected=" << expected << " actual=" << actual << '\n';
            return false;
        }
        return true;
    }

    /// Serves until a client calls shutdownServer(), then until every call returned.
    int serveUntilStopped(const char* const endpoint, const rpc::FunctionCollection& functions,
                          const rpc::ServerOptions& options = {})
    {
        rpc::Server server{endpoint, functions, options};
        while (!gStopRequested.load(std::memory_order_acquire))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        server.requestStop();
        server.run();
        return EXIT_SUCCESS;
    }

    int runServer(const char* const endpoint)
    {
        rpc::FunctionCollection collection;
        collection.bind("addOne", &addOne);
        collection.bind("countManualStackText", &countManualStackText);
        collection.bind("mutate", &mutate);
        collection.bind("callCallback", &callCallback);
        collection.bind("nestedServer", &nestedServer);
        collection.bind("crashServer", &crashServer);
        collection.bind("shutdownServer", &shutdownServer);
        rpc::ServerOptions options{};
        options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<Callback, StubsPerType>{"Callback"}};
        return serveUntilStopped(endpoint, collection, options);
    }

    int runCopyCStringServer(const char* const endpoint)
    {
        rpc::FunctionCollection collection;
        collection.bind("callTextCallbackMany", &callTextCallbackMany);
        collection.bind("shutdownServer", &shutdownServer);
        rpc::ServerOptions options{};
        options.callbackStubs =
            rpc::CallbackStubs{rpc::CallbackStubSet<TextCallback, StubsPerType>{"OnText", rpc::CopyCString<0U>{}}};
        return serveUntilStopped(endpoint, collection, options);
    }

    int runPointerExchangeServer(const char* const endpoint)
    {
        mpcabi::heap::ServerHeap heap{pointerExchangeHeapName(endpoint), PointerExchangeReservedBytes,
                                      PointerExchangeSegmentBytes, PointerExchangeMaxSegments};
        gPointerExchangeHeap = &heap;

        rpc::FunctionCollection collection;
        collection.bind("allocateServerPair", &allocateServerPair);
        collection.bind("checkAndRewritePair", &checkAndRewritePair);
        collection.bind("freeServerPair", &freeServerPair);
        collection.bind("shutdownServer", &shutdownServer);
        const int result = serveUntilStopped(endpoint, collection);
        gPointerExchangeHeap = nullptr;
        return result;
    }

    mpcabi::heap::ClientHeap openPointerExchangeHeap(const char* const endpoint)
    {
        const std::string heapName = pointerExchangeHeapName(endpoint);
        const std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds{5};

        while (std::chrono::steady_clock::now() < deadline)
        {
            try
            {
                return mpcabi::heap::ClientHeap{heapName};
            }
            catch (const std::exception&)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds{10});
            }
        }

        return mpcabi::heap::ClientHeap{heapName};
    }

    int runPointerExchangeClient(const char* const endpoint)
    {
        mpcabi::heap::ClientHeap heap = openPointerExchangeHeap(endpoint);
        rpc::Client client = rpc::connect(endpoint);

        const auto allocateServerPairRemote = client.get<decltype(&allocateServerPair)>("allocateServerPair");
        const auto checkAndRewritePairRemote = client.get<decltype(&checkAndRewritePair)>("checkAndRewritePair");
        const auto freeServerPairRemote = client.get<decltype(&freeServerPair)>("freeServerPair");
        const auto stopRemote = client.get<decltype(&shutdownServer)>("shutdownServer");

        bool ok = true;

        const SharedIntPair serverPair = allocateServerPairRemote(10, 20);
        ok = expectEqual(serverPair.status, 0, "server allocation status") && ok;
        ok = expectEqual(static_cast<int>(mpcabi::detail::addressFromPointer(serverPair.values) == serverPair.address),
                         1, "server pointer address visible in client") &&
             ok;
        ok = expectEqual(serverPair.values[0], 10, "client reads server allocation first") && ok;
        ok = expectEqual(serverPair.values[1], 20, "client reads server allocation second") && ok;

        serverPair.values[0] = 11;
        serverPair.values[1] = 21;
        const SharedIntPairCheck serverCheck =
            checkAndRewritePairRemote(serverPair.values, serverPair.address, 11, 21, 12, 22);
        ok = expectEqual(serverCheck.status, 0, "server allocation check status") && ok;
        ok = expectEqual(static_cast<int>(serverCheck.observedAddress == serverPair.address), 1,
                         "server sees its allocation at same address") &&
             ok;
        ok = expectEqual(serverPair.values[0], 12, "client reads server rewrite first") && ok;
        ok = expectEqual(serverPair.values[1], 22, "client reads server rewrite second") && ok;

        auto* const clientPair = static_cast<int*>(heap.malloc(sizeof(int) * 2U));
        const std::uintptr_t clientPairAddress = mpcabi::detail::addressFromPointer(clientPair);
        clientPair[0] = 30;
        clientPair[1] = 40;

        const SharedIntPairCheck clientCheck = checkAndRewritePairRemote(clientPair, clientPairAddress, 30, 40, 31, 41);
        ok = expectEqual(clientCheck.status, 0, "client allocation check status") && ok;
        ok = expectEqual(static_cast<int>(clientCheck.observedAddress == clientPairAddress), 1,
                         "server sees client allocation at same address") &&
             ok;
        ok = expectEqual(clientPair[0], 31, "client reads client rewrite first") && ok;
        ok = expectEqual(clientPair[1], 41, "client reads client rewrite second") && ok;

        ok = expectEqual(freeServerPairRemote(serverPair.values), 0, "server free server allocation") && ok;
        heap.free(clientPair);
        ok = expectEqual(stopRemote(), 0, "shutdown pointer exchange server") && ok;

        return ok ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    int runBasicClient(const char* const endpoint)
    {
        rpc::Client client = rpc::connect(endpoint);
        const auto addOneRemote = client.get<decltype(&addOne)>("addOne");
        const auto mutateRemote = client.get<decltype(&mutate)>("mutate");
        const auto callbackRemote = client.get<decltype(&callCallback)>("callCallback");
        const auto manualCountRemote = client.getManual<ManualCountText>(
            "countManualStackText", [](rpc::ManualCall<int>& call, const char* const text, const int suffix)
            { return call.invoke(call.pushCString(text), suffix); });

        bool ok = true;
        ok = expectEqual(addOneRemote(41), 42, "addOne") && ok;
        ok = expectEqual(manualCountRemote("manual multiprocess stack", 5), 30, "manual stack call") && ok;

        int values[3] = {1, 2, 3};
        IntBuffer buffer{values, 3U};
        ok = expectEqual(mutateRemote(buffer), 3, "mutate return") && ok;
        ok = expectEqual(values[0], 11, "mutate values[0]") && ok;
        ok = expectEqual(values[1], 12, "mutate values[1]") && ok;
        ok = expectEqual(values[2], 13, "mutate values[2]") && ok;

        gCallbackValue = 0;
        const rpc::CallbackGuard<Callback> recording =
            client.registerCallbackWithGuard<Callback>("Callback",
                                                       [](rpc::CallbackCall&, const int value)
                                                       {
                                                           gCallbackValue = value;
                                                           return value + 1;
                                                       });
        ok = expectEqual(callbackRemote(10, recording.get()), 13, "callback return") && ok;
        ok = expectEqual(gCallbackValue, 11, "callback side effect") && ok;
        return ok ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    /// Exit code of mode client-crash-after-connect, which test_multiprocess.cpp expects.
    constexpr int ConnectedThenDiedExitCode = 66;

    int runCrashAfterConnectClient(const char* const endpoint)
    {
        const rpc::Client client = rpc::connect(endpoint);
        static_cast<void>(client);
        std::_Exit(ConnectedThenDiedExitCode);
    }

    int runNestedClient(const char* const endpoint)
    {
        rpc::Client client = rpc::connect(endpoint);
        const auto callbackRemote = client.get<decltype(&callCallback)>("callCallback");
        gNestedRemote = client.get<NestedFunction>("nestedServer");
        const rpc::CallbackGuard<Callback> nested0 = client.registerCallbackWithGuard<Callback>(
            "Callback",
            [&client](rpc::CallbackCall&, const int value)
            {
                const rpc::CallbackGuard<Callback> nested1 = client.registerCallbackWithGuard<Callback>(
                    "Callback", [](rpc::CallbackCall&, const int nestedValue) { return nestedValue + 1; });
                return gNestedRemote(value + 1, nested1.get()) + 1;
            });
        const int value = callbackRemote(1, nested0.get());
        return expectEqual(value, 8, "nested callback") ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    int runCopyCStringClient(const char* const endpoint)
    {
        rpc::Client client = rpc::connect(endpoint);
        const auto callMany = client.get<CallTextMany>("callTextCallbackMany");
        const auto stopRemote = client.get<decltype(&shutdownServer)>("shutdownServer");
        const std::size_t length = std::strlen(ServerText);
        const rpc::CallbackGuard<TextCallback> callback = client.registerCallbackWithGuard<TextCallback>(
            "OnText",
            [length](rpc::CallbackCall& call, const char* const text)
            {
                if (!call.isRemoteCopyAvailable(text))
                {
                    return -1;
                }
                const char* const copy = call.copyCString(text);
                if (std::strcmp(copy, ServerText) != 0)
                {
                    return -2;
                }
                const rpc::ByteView bytes = call.copyBuffer(text, length + 1U);
                if (std::memcmp(bytes.data, ServerText, length + 1U) != 0)
                {
                    return -3;
                }
                return static_cast<int>(length);
            });

        const int count = 16;
        const int expected = static_cast<int>(length) * count;
        bool ok = true;
        ok = expectEqual(callMany(callback.get(), count), expected, "copies of the server's strings") && ok;
        ok = expectEqual(callMany(callback.get(), count), expected, "copies in the stack of a later call") && ok;
        ok = expectEqual(stopRemote(), 0, "shutdown copy-cstring server") && ok;
        return ok ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    int runStopClient(const char* const endpoint)
    {
        rpc::Client client = rpc::connect(endpoint);
        const auto stopRemote = client.get<decltype(&shutdownServer)>("shutdownServer");
        return expectEqual(stopRemote(), 0, "shutdownServer") ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    /// Exit code of mode client-call-and-die, which test_multiprocess.cpp expects.
    constexpr int CallerDiedExitCode = 67;

    using AddOne = int (*)(int);

    /// The Client of mode client-namespace-scope; its destructor runs after main returned.
    rpc::Client gNamespaceClient;

    int runCallAndDieClient(const char* const endpoint)
    {
        rpc::Client client = rpc::connect(endpoint);
        if (!expectEqual(client.get<AddOne>("addOne")(41), 42, "addOne before dying"))
        {
            return EXIT_FAILURE;
        }
        // Ends the process as a kill does: no destructor, close() or atexit handler runs.
        std::_Exit(CallerDiedExitCode);
    }

    int runNamespaceScopeClient(const char* const endpoint)
    {
        gNamespaceClient = rpc::connect(endpoint);
        return expectEqual(gNamespaceClient.get<AddOne>("addOne")(41), 42, "addOne of the namespace-scope client")
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }

    /// The callback of mode client-heap-growth: reads the value its pointer argument points to.
    using OnGrown = int (*)(const int*);

    int runHeapGrowthClient(const char* const endpoint)
    {
        rpc::Client client = rpc::connect(endpoint);
        // The server created the heap before its Server, so it exists once connect returned.
        const mpcabi::heap::ClientHeap heap{std::string{endpoint} + ".grown"};
        const OnGrown callback = client.registerCallback<OnGrown>(
            "OnGrown", [&heap](rpc::CallbackCall& call, const int* const value) { return *call.resolve(value, heap); });
        // The server adds a segment, then passes a pointer into it.
        return expectEqual(client.get<int (*)(OnGrown, int)>("fillGrown")(callback, 4242), 4242,
                           "the value in a segment added after the client opened the heap")
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }

    int runClient(const std::string_view mode, const char* const endpoint)
    {
        if (mode == "client-basic")
        {
            return runBasicClient(endpoint);
        }
        if (mode == "client-nested")
        {
            return runNestedClient(endpoint);
        }
        if (mode == "client-crash-after-connect")
        {
            return runCrashAfterConnectClient(endpoint);
        }
        if (mode == "client-stop")
        {
            return runStopClient(endpoint);
        }
        if (mode == "client-pointer-exchange")
        {
            return runPointerExchangeClient(endpoint);
        }
        if (mode == "client-copy-cstring")
        {
            return runCopyCStringClient(endpoint);
        }
        if (mode == "client-call-and-die")
        {
            return runCallAndDieClient(endpoint);
        }
        if (mode == "client-namespace-scope")
        {
            return runNamespaceScopeClient(endpoint);
        }
        if (mode == "client-heap-growth")
        {
            return runHeapGrowthClient(endpoint);
        }
        std::cerr << "unknown client mode: " << mode << '\n';
        return EXIT_FAILURE;
    }
} // namespace

int main(int argc, char** argv)
{
    try
    {
        if (argc != 3)
        {
            std::cerr << "usage: multiprocess_peer <mode> <endpoint>\n";
            return EXIT_FAILURE;
        }
        const std::string mode{argv[1]};
        const char* const endpoint = argv[2];
        if (mode == "server")
        {
            return runServer(endpoint);
        }
        if (mode == "pointer-exchange-server")
        {
            return runPointerExchangeServer(endpoint);
        }
        if (mode == "copy-cstring-server")
        {
            return runCopyCStringServer(endpoint);
        }
        return runClient(mode, endpoint);
    }
    catch (const std::exception& exception)
    {
        std::cerr << "multiprocess_peer failed: " << exception.what() << '\n';
        return EXIT_FAILURE;
    }
    catch (...)
    {
        std::cerr << "multiprocess_peer failed: unknown exception\n";
        return EXIT_FAILURE;
    }
}
