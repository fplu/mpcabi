#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/heap/shared_structs.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/os/virtual_memory.hpp>
#include <mpcabi/rpc.hpp>
#include <mpcabi/thread/shared_sync.hpp>
#include <new>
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
    using GuardedTextCallback = int (*)(const char*);
    using CallTextMany = int (*)(GuardedTextCallback, int);
    using ManualCountText = int (*)(const char* text, int suffix);
    using Rpc = mpcabi::Rpc;

    std::atomic<bool> gStopRequested{false};
    NestedFunction gNestedRemote = nullptr;
    mpcabi::heap::ServerHeap* gPointerExchangeHeap = nullptr;
    int gCallbackValue = 0;
    volatile std::uintptr_t gInvalidFaultAddress = 0x1U;

    constexpr std::uint64_t FaultInfoMagic = 0x4D50434142494654ULL;
    constexpr std::size_t FaultReservedBytes = 65536U;
    constexpr std::size_t FaultSegmentBytes = 16384U;
    constexpr std::size_t FaultMaxSegments = 4U;
    constexpr int FaultExpectedValue = 73;
    constexpr int FaultBackendUnsupportedExitCode = 77;

#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(undefined_behavior_sanitizer)
#define MPCABI_TEST_SANITIZER_BUILD 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_UNDEFINED__)
#define MPCABI_TEST_SANITIZER_BUILD 1
#endif

    bool sanitizerBuild() noexcept
    {
#if defined(MPCABI_TEST_SANITIZER_BUILD)
        return true;
#else
        return false;
#endif
    }

    struct FaultInfo final
    {
        std::atomic<std::uint64_t> magic;
        mpcabi::thread::SharedEventWord stopEvent;
        std::uint64_t reservedBytes;
        std::uint64_t segmentBytes;
        std::uint64_t fixedBaseAddress;
        std::uint64_t valueAddress;
        int expectedValue;
        std::uint32_t reserved;
    };

    std::string faultHeapName(const char* const endpoint)
    {
        return std::string{endpoint} + ".fault.heap";
    }

    std::string faultInfoName(const char* const endpoint)
    {
        return std::string{endpoint} + ".fault.info";
    }

    std::string pointerExchangeHeapName(const char* const endpoint)
    {
        return std::string{endpoint} + ".pointer.exchange.heap";
    }

    constexpr std::size_t PointerExchangeReservedBytes = 65536U;
    constexpr std::size_t PointerExchangeSegmentBytes = 16384U;
    constexpr std::size_t PointerExchangeMaxSegments = 4U;

    std::uint64_t hashEndpoint(const char* const endpoint) noexcept
    {
        std::uint64_t hash = 1469598103934665603ULL;
        std::size_t index = 0U;
        while (endpoint[index] != '\0')
        {
            hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(endpoint[index]));
            hash *= 1099511628211ULL;
            ++index;
        }
        return hash;
    }

    void* fixedFaultBase(const char* const endpoint) noexcept
    {
        constexpr std::uintptr_t base = 0x530000000000ULL;
        constexpr std::uintptr_t stride = 0x01000000ULL;
        const std::uintptr_t slot = static_cast<std::uintptr_t>(hashEndpoint(endpoint) & 0xFFULL);
        return mpcabi::detail::pointerFromAddress<void>(base + (slot * stride));
    }

    bool waitForFaultInfoReady(FaultInfo& info) noexcept
    {
        const std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (info.magic.load(std::memory_order_acquire) == FaultInfoMagic)
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        return false;
    }

    extern "C" int addOne(int value)
    {
        return value + 1;
    }

    extern "C" int countManualStackText(mpcabi::RemoteStackAddress<char> text, int suffix)
    {
        const char* const data = mpcabi::currentStackPointer(text);
        return static_cast<int>(std::strlen(data)) + suffix;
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

    extern "C" int callTextCallbackMany(GuardedTextCallback callback, const int count)
    {
        if (callback == nullptr)
        {
            return -100;
        }
        int total = 0;
        for (int index = 0; index < count; ++index)
        {
            total += callback("server-local callback text");
        }
        return total;
    }

    extern "C" int shutdownServer()
    {
        gStopRequested.store(true, std::memory_order_release);
        return 0;
    }

    extern "C" int recordingCallback(int value)
    {
        gCallbackValue = value;
        return value + 1;
    }

    extern "C" int nestedCallback1(int value)
    {
        return value + 1;
    }

    extern "C" int nestedCallback0(int value)
    {
        return gNestedRemote(value + 1, &nestedCallback1) + 1;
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

    int runServer(const char* const endpoint)
    {
        Rpc::FunctionCollection collection{mpcabi::UseTypes<IntBuffer>{}};
        collection.bind("addOne", &addOne);
        collection.bind("countManualStackText", &countManualStackText);
        collection.bind("mutate", &mutate);
        collection.bind("callCallback", &callCallback);
        collection.bind("nestedServer", &nestedServer);
        collection.bind("shutdownServer", &shutdownServer);

        mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<Callback, 4U>{"Callback"}};
        Rpc::Server server{endpoint, collection, callbackStubs, mpcabi::StackBytes{8192U}, mpcabi::QueueCapacity{6U}};
        while (!gStopRequested.load(std::memory_order_acquire))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        server.requestStop();
        return EXIT_SUCCESS;
    }

    int runMaterializedCallbackServer(const char* const endpoint)
    {
        Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
        collection.bind("callTextCallbackMany", &callTextCallbackMany);
        collection.bind("shutdownServer", &shutdownServer);

        mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<GuardedTextCallback, 4U>{"OnText"}};
        Rpc::Server server{endpoint, collection, callbackStubs, mpcabi::StackBytes{8192U}, mpcabi::QueueCapacity{6U}};
        while (!gStopRequested.load(std::memory_order_acquire))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        server.requestStop();
        return EXIT_SUCCESS;
    }

    int runPointerExchangeServer(const char* const endpoint)
    {
        mpcabi::heap::ServerHeap heap{pointerExchangeHeapName(endpoint), PointerExchangeReservedBytes,
                                      PointerExchangeSegmentBytes, PointerExchangeMaxSegments};
        gPointerExchangeHeap = &heap;

        Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
        collection.bind("allocateServerPair", &allocateServerPair);
        collection.bind("checkAndRewritePair", &checkAndRewritePair);
        collection.bind("freeServerPair", &freeServerPair);
        collection.bind("shutdownServer", &shutdownServer);

        Rpc::Server server{endpoint, collection, mpcabi::StackBytes{8192U}, mpcabi::QueueCapacity{6U}};
        while (!gStopRequested.load(std::memory_order_acquire))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        server.requestStop();

        gPointerExchangeHeap = nullptr;
        return EXIT_SUCCESS;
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
        Rpc::Remote remote = Rpc::connect(
            endpoint,
            mpcabi::UseTypes<>{});

        auto allocateServerPairRemote = remote.get<decltype(&allocateServerPair)>("allocateServerPair");
        auto checkAndRewritePairRemote = remote.get<decltype(&checkAndRewritePair)>("checkAndRewritePair");
        auto freeServerPairRemote = remote.get<decltype(&freeServerPair)>("freeServerPair");
        auto stopRemote = remote.get<decltype(&shutdownServer)>("shutdownServer");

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
        Rpc::Remote remote = Rpc::connect(
            endpoint,
            mpcabi::UseTypes<IntBuffer>{});
        auto addOneRemote = remote.get<decltype(&addOne)>("addOne");
        auto mutateRemote = remote.get<decltype(&mutate)>("mutate");
        auto callbackRemote = remote.get<decltype(&callCallback)>("callCallback");
        auto manualCountRemote = remote.getManual<ManualCountText>(
            "countManualStackText",
            [](mpcabi::ManualCall<int>& call, const char* const text, const int suffix)
            {
                const mpcabi::RemoteStackAddress<char> remoteText = call.push(text, std::strlen(text) + 1U);
                return call.invoke(remoteText, suffix);
            });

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
        auto recording =
            remote.registerCallbackWithGuard<Callback>("Callback",
                                                       [](mpcabi::CallbackCall& call, const int value) noexcept
                                                       {
                                                           static_cast<void>(call);
                                                           gCallbackValue = value;
                                                           return value + 1;
                                                       });
        ok = expectEqual(callbackRemote(10, recording.get()), 13, "callback return") && ok;
        ok = expectEqual(gCallbackValue, 11, "callback side effect") && ok;
        return ok ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    int runCrashAfterConnectClient(const char* const endpoint)
    {
        Rpc::Remote remote = Rpc::connect(
            endpoint,
            mpcabi::UseTypes<IntBuffer>{});
        static_cast<void>(remote);
        std::_Exit(66);
    }

    mpcabi::os::SharedMemory openSessionStateForTest(const char* const sessionEndpoint)
    {
        const std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (std::chrono::steady_clock::now() < deadline)
        {
            try
            {
                return mpcabi::os::SharedMemory::openExisting(sessionEndpoint, sizeof(mpcabi::ChannelState));
            }
            catch (const std::exception&)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
        }
        return mpcabi::os::SharedMemory::openExisting(sessionEndpoint, sizeof(mpcabi::ChannelState));
    }

    int runDieHoldingSessionMutexClient(const char* const endpoint)
    {
        mpcabi::ClientConnector connector{endpoint};
        const std::array<char, mpcabi::MaxEndpointNameBytes> sessionEndpoint = connector.connect();
        mpcabi::os::SharedMemory memory = openSessionStateForTest(sessionEndpoint.data());
        auto* const state = static_cast<mpcabi::ChannelState*>(memory.data());
        mpcabi::thread::SharedPriorityMutexRef mutex{state->clientToServer.mutex};
        mutex.lock();
        std::_Exit(67);
    }

    int runNestedClient(const char* const endpoint)
    {
        Rpc::Remote remote = Rpc::connect(
            endpoint,
            mpcabi::UseTypes<IntBuffer>{});
        auto callbackRemote = remote.get<decltype(&callCallback)>("callCallback");
        gNestedRemote = remote.get<NestedFunction, 1U>("nestedServer");
        auto nested0 = remote.registerCallbackWithGuard<Callback>(
            "Callback",
            [&remote](mpcabi::CallbackCall& call, const int value) noexcept
            {
                static_cast<void>(call);
                auto nested1 = remote.registerCallbackWithGuard<Callback>(
                    "Callback",
                    [](mpcabi::CallbackCall& nestedCall, const int nestedValue) noexcept
                    {
                        static_cast<void>(nestedCall);
                        return nestedValue + 1;
                    });
                return gNestedRemote(value + 1, nested1.get()) + 1;
            });
        const int value = callbackRemote(1, nested0.get());
        return expectEqual(value, 8, "nested callback") ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    int runMaterializedCallbackClient(const char* const endpoint)
    {
        Rpc::Remote remote = Rpc::connect(
            endpoint,
            mpcabi::UseTypes<>{});
        auto callMany = remote.get<CallTextMany>("callTextCallbackMany");
        auto stopRemote = remote.get<decltype(&shutdownServer)>("shutdownServer");
        auto callback = remote.registerCallbackWithGuard<GuardedTextCallback>(
            "OnText",
            [](mpcabi::CallbackCall& call, const char* const text) noexcept
            {
                try
                {
                    if (!call.isRemoteCopyAvailable(text))
                    {
                        return -1;
                    }
                    const char* const resolved = call.resolveNullTerminated(text);
                    if (std::strcmp(resolved, "server-local callback text") != 0)
                    {
                        return -2;
                    }
                    const mpcabi::ByteView bytes = call.copyBufferFromRemote(text, std::strlen(resolved) + 1U);
                    if (bytes.size != (std::strlen(resolved) + 1U))
                    {
                        return -3;
                    }
                    return static_cast<int>(std::strlen(resolved));
                }
                catch (...)
                {
                    return -4;
                }
            });

        const int count = 64;
        const int expected = static_cast<int>(std::strlen("server-local callback text")) * count;
        bool ok = true;
        ok = expectEqual(callMany(callback.get(), count), expected, "materialized callback remote string copies") && ok;
        ok =
            expectEqual(callMany(callback.get(), count), expected, "materialized callback stack copies are reusable") &&
            ok;
        ok = expectEqual(stopRemote(), 0, "shutdown materialized callback server") && ok;
        return ok ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    int runStopClient(const char* const endpoint)
    {
        Rpc::Remote remote = Rpc::connect(
            endpoint,
            mpcabi::UseTypes<IntBuffer>{});
        auto stopRemote = remote.get<decltype(&shutdownServer)>("shutdownServer");
        return expectEqual(stopRemote(), 0, "shutdownServer") ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    int runFaultServer(const char* const endpoint)
    {
        const std::string heapName = faultHeapName(endpoint);
        const std::string infoName = faultInfoName(endpoint);
        void* const fixedBase = fixedFaultBase(endpoint);
        mpcabi::os::VirtualAddressWindow window =
            mpcabi::os::VirtualAddressWindow::reserveAt(fixedBase, FaultReservedBytes);
        mpcabi::heap::SharedHeap heap = mpcabi::heap::SharedHeap::createNewAt(
            heapName, FaultReservedBytes, FaultSegmentBytes, FaultMaxSegments, window.base());
        auto* const value = static_cast<int*>(heap.malloc(sizeof(int)));
        *value = FaultExpectedValue;

        mpcabi::os::SharedMemory infoMemory = mpcabi::os::SharedMemory::createNew(infoName, sizeof(FaultInfo));
        auto* const info = static_cast<FaultInfo*>(infoMemory.data());
        new (&info->magic) std::atomic<std::uint64_t>{0U};
        mpcabi::thread::initializeSharedEvent(info->stopEvent, (infoName + ".stop").c_str(), false);
        info->reservedBytes = static_cast<std::uint64_t>(FaultReservedBytes);
        info->segmentBytes = static_cast<std::uint64_t>(FaultSegmentBytes);
        info->fixedBaseAddress = static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(window.base()));
        info->valueAddress = static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(value));
        info->expectedValue = FaultExpectedValue;
        info->reserved = 0U;
        info->magic.store(FaultInfoMagic, std::memory_order_release);

        mpcabi::thread::SharedEventRef stopEvent{info->stopEvent};
        stopEvent.wait();
        return EXIT_SUCCESS;
    }

    int runFaultClient(const char* const endpoint)
    {
        if (sanitizerBuild())
        {
            return FaultBackendUnsupportedExitCode;
        }
        const std::string heapName = faultHeapName(endpoint);
        const std::string infoName = faultInfoName(endpoint);
        mpcabi::os::SharedMemory infoMemory = mpcabi::os::SharedMemory::openExisting(infoName, sizeof(FaultInfo));
        auto* const info = static_cast<FaultInfo*>(infoMemory.data());
        if (!waitForFaultInfoReady(*info))
        {
            std::cerr << "fault info was not initialized\n";
            return EXIT_FAILURE;
        }

        void* const fixedBase =
            mpcabi::detail::pointerFromAddress<void>(static_cast<std::uintptr_t>(info->fixedBaseAddress));
        mpcabi::os::VirtualAddressWindow window =
            mpcabi::os::VirtualAddressWindow::reserveAt(fixedBase, static_cast<std::size_t>(info->reservedBytes));
        mpcabi::os::SharedMemory controlMemory =
            mpcabi::os::SharedMemory::openExisting(heapName + ".heap.control", sizeof(mpcabi::heap::HeapControlBlock));
        auto* const control = static_cast<mpcabi::heap::HeapControlBlock*>(controlMemory.data());
        const mpcabi::heap::FaultAddressResolution registration =
            mpcabi::heap::registerFaultMappedHeap(heapName.c_str(), *control);
        if ((registration != mpcabi::heap::FaultAddressResolution::AlreadyMappedCommittedRange) &&
            (registration != mpcabi::heap::FaultAddressResolution::MappedCommittedRange))
        {
            std::cerr << "fault heap registration failed\n";
            return EXIT_FAILURE;
        }

        if (!mpcabi::heap::faultMappingBackendAvailable())
        {
            std::cerr << "fault backend is unavailable on this host\n";
            return FaultBackendUnsupportedExitCode;
        }
        mpcabi::heap::FaultMappingGuard guard{};
        if (!guard.installed())
        {
            std::cerr << "fault guard was not installed\n";
            return FaultBackendUnsupportedExitCode;
        }

        const auto* const pointer =
            mpcabi::detail::pointerFromAddress<const volatile int>(static_cast<std::uintptr_t>(info->valueAddress));
        const int value = *pointer;
        if (value != info->expectedValue)
        {
            std::cerr << "fault mapped value mismatch expected=" << info->expectedValue << " actual=" << value << '\n';
            return EXIT_FAILURE;
        }
        const mpcabi::heap::FaultAddressResolution after = mpcabi::heap::probeFaultAddress(
            mpcabi::detail::pointerFromAddress<const void>(static_cast<std::uintptr_t>(info->valueAddress)));
        if (after != mpcabi::heap::FaultAddressResolution::AlreadyMappedCommittedRange)
        {
            std::cerr << "fault mapped range was not recorded as mapped\n";
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    }

    int runFaultNegativeClient(const char* const endpoint)
    {
        if (sanitizerBuild())
        {
            return FaultBackendUnsupportedExitCode;
        }
        const std::string infoName = faultInfoName(endpoint);
        mpcabi::os::SharedMemory infoMemory = mpcabi::os::SharedMemory::openExisting(infoName, sizeof(FaultInfo));
        auto* const info = static_cast<FaultInfo*>(infoMemory.data());
        if (!waitForFaultInfoReady(*info))
        {
            return EXIT_FAILURE;
        }
        if (!mpcabi::heap::faultMappingBackendAvailable())
        {
            return FaultBackendUnsupportedExitCode;
        }
        mpcabi::heap::FaultMappingGuard guard{};
        if (!guard.installed())
        {
            return FaultBackendUnsupportedExitCode;
        }
        const std::uintptr_t invalidAddress = gInvalidFaultAddress;
        const auto* const pointer = mpcabi::detail::pointerFromAddress<const volatile int>(invalidAddress);
        const int value = *pointer;
        static_cast<void>(value);
        return EXIT_FAILURE;
    }

    int runFaultStop(const char* const endpoint)
    {
        const std::string infoName = faultInfoName(endpoint);
        mpcabi::os::SharedMemory infoMemory = mpcabi::os::SharedMemory::openExisting(infoName, sizeof(FaultInfo));
        auto* const info = static_cast<FaultInfo*>(infoMemory.data());
        if (!waitForFaultInfoReady(*info))
        {
            return EXIT_FAILURE;
        }
        mpcabi::thread::SharedEventRef stopEvent{info->stopEvent};
        stopEvent.set();
        return EXIT_SUCCESS;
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
        if (mode == "client-die-holding-session-mutex")
        {
            return runDieHoldingSessionMutexClient(endpoint);
        }
        if (mode == "client-stop")
        {
            return runStopClient(endpoint);
        }
        if (mode == "client-pointer-exchange")
        {
            return runPointerExchangeClient(endpoint);
        }
        if (mode == "client-materialized-callback")
        {
            return runMaterializedCallbackClient(endpoint);
        }
        if (mode == "fault-client")
        {
            return runFaultClient(endpoint);
        }
        if (mode == "fault-client-negative")
        {
            return runFaultNegativeClient(endpoint);
        }
        if (mode == "fault-stop")
        {
            return runFaultStop(endpoint);
        }
        std::cerr << "unknown client mode: " << mode << '\n';
        return EXIT_FAILURE;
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
        if (mode == "fault-server")
        {
            return runFaultServer(endpoint);
        }
        if (mode == "pointer-exchange-server")
        {
            return runPointerExchangeServer(endpoint);
        }
        if (mode == "materialized-callback-server")
        {
            return runMaterializedCallbackServer(endpoint);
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
