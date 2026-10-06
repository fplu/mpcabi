#include "ipc_traits.hpp"
#include "process_setup.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mpcabi/heap.hpp>
#include <mpcabi/rpc.hpp>
#include <string>
#include <thread>

namespace
{
    using Rpc = mpcabi::Rpc;

    constexpr std::size_t HeapReservedBytes = 65536U;
    constexpr std::size_t HeapSegmentBytes = 16384U;
    constexpr std::size_t HeapMaxSegments = 4U;

    std::atomic<bool> gStopRequested{false};
    std::unique_ptr<mpcabi::heap::ServerHeap> gOwnerHeap{};
    std::unique_ptr<mpcabi::heap::ClientHeap> gProxyHeap{};
    std::unique_ptr<mpcabi::heap::ClientHeap> gClientHeap{};

    ReadmeAllocateText gOwnerAllocateText = nullptr;
    ReadmeFreeText gOwnerFreeText = nullptr;
    ReadmeShutdown gOwnerShutdown = nullptr;
    ReadmeFoo foo = nullptr;
    ReadmeShutdown shutdown_proxy = nullptr;

    ReadmeStackString stackString(const char* const text) noexcept
    {
        return ReadmeStackString{text, std::strlen(text)};
    }

    char* copyToHeap(mpcabi::heap::ServerHeap& heap, const ReadmeStackString text)
    {
        char* const result = static_cast<char*>(heap.malloc(text.size + 1U));
        if (result == nullptr)
        {
            return nullptr;
        }
        std::memcpy(result, text.data, text.size);
        result[text.size] = '\0';
        return result;
    }

    int checksum(const char* const text) noexcept
    {
        if (text == nullptr)
        {
            return -1000;
        }
        int value = 0;
        for (std::size_t index = 0U; text[index] != '\0'; ++index)
        {
            value += static_cast<unsigned char>(text[index]);
        }
        return value;
    }

    bool textEquals(const char* const left, const char* const right) noexcept
    {
        return (left != nullptr) && (right != nullptr) && (std::strcmp(left, right) == 0);
    }

    int waitUntilStopped(Rpc::Server& server)
    {
        while (!gStopRequested.load(std::memory_order_acquire))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        server.requestStop();
        gStopRequested.store(false, std::memory_order_release);
        return EXIT_SUCCESS;
    }
} // namespace

extern "C" int add(const int left, const int right) noexcept
{
    return left + right;
}

extern "C" int trivial_shutdown() noexcept
{
    gStopRequested.store(true, std::memory_order_release);
    return 0;
}

extern "C" char* owner_allocate_text(const ReadmeStackString text) noexcept
{
    if (gOwnerHeap == nullptr)
    {
        return nullptr;
    }
    return copyToHeap(*gOwnerHeap, text);
}

extern "C" int owner_free_text(char* const text) noexcept
{
    if (gOwnerHeap == nullptr)
    {
        return -1;
    }
    gOwnerHeap->free(text);
    return 0;
}

extern "C" int owner_shutdown() noexcept
{
    gStopRequested.store(true, std::memory_order_release);
    return 0;
}

extern "C" int foo_impl(const ReadmeStackString stackText, const char* const sharedText,
                        const ReadmePrintLine printLine) noexcept
{
    if ((gProxyHeap == nullptr) || (gOwnerAllocateText == nullptr) || (gOwnerFreeText == nullptr) ||
        (printLine == nullptr))
    {
        return -1;
    }
    if (!gProxyHeap->heap().contains(sharedText))
    {
        return -2;
    }

    char* const callbackText = gOwnerAllocateText(stackString("callback: shared heap through reentrant callback"));
    if (callbackText == nullptr)
    {
        return -3;
    }

    const int callbackResult = printLine(callbackText);
    const int result = checksum(stackText.data) + checksum(sharedText) + callbackResult;
    static_cast<void>(gOwnerFreeText(callbackText));
    return result;
}

extern "C" int proxy_shutdown() noexcept
{
    if (gOwnerShutdown != nullptr)
    {
        static_cast<void>(gOwnerShutdown());
    }
    gStopRequested.store(true, std::memory_order_release);
    return 0;
}

extern "C" int client_print_line(const char* const text) noexcept
{
    if ((text == nullptr) || (!textEquals(text, "callback: shared heap through reentrant callback")))
    {
        return -10;
    }
    return checksum(text);
}

int runTrivialServer(const char* const endpoint)
{
    Rpc::FunctionCollection collection{mpcabi::UseTypes<>{}};
    collection.bind("add", &add);
    collection.bind("shutdown", &trivial_shutdown);
    Rpc::Server server{endpoint, collection};
    return waitUntilStopped(server);
}

int runTrivialClient(const char* const endpoint)
{
    Rpc::Remote remote = Rpc::connect(
        endpoint,
        mpcabi::UseTypes<>{});
    ReadmeAdd addRemote = remote.get<ReadmeAdd>("add");
    ReadmeShutdown shutdownRemote = remote.get<ReadmeShutdown>("shutdown");
    const int result = addRemote(40, 2);
    static_cast<void>(shutdownRemote());
    return (result == 42) ? EXIT_SUCCESS : EXIT_FAILURE;
}

int runOwnerServer(const char* const endpoint, const char* const heapName)
{
    gOwnerHeap =
        std::make_unique<mpcabi::heap::ServerHeap>(heapName, HeapReservedBytes, HeapSegmentBytes, HeapMaxSegments);

    Rpc::FunctionCollection collection{mpcabi::UseTypes<ReadmeStackString>{}};
    collection.bind("owner_allocate_text", &owner_allocate_text);
    collection.bind("owner_free_text", &owner_free_text);
    collection.bind("owner_shutdown", &owner_shutdown);
    Rpc::Server server{endpoint, collection};
    const int result = waitUntilStopped(server);
    gOwnerHeap.reset();
    return result;
}

int runProxyServer(const char* const proxyEndpoint, const char* const ownerEndpoint, const char* const heapName)
{
    gProxyHeap = std::make_unique<mpcabi::heap::ClientHeap>(heapName);
    Rpc::Remote owner = Rpc::connect(
        ownerEndpoint,
        mpcabi::UseTypes<ReadmeStackString>{});
    gOwnerAllocateText = owner.get<ReadmeAllocateText>("owner_allocate_text");
    gOwnerFreeText = owner.get<ReadmeFreeText>("owner_free_text");
    gOwnerShutdown = owner.get<ReadmeShutdown>("owner_shutdown");

    Rpc::FunctionCollection collection{mpcabi::UseTypes<ReadmeStackString>{}};
    collection.bind("foo", &foo_impl);
    collection.bind("shutdown_proxy", &proxy_shutdown);
    mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<ReadmePrintLine, 4U>{"ReadmePrintLine"}};
    Rpc::Server server{proxyEndpoint, collection, callbackStubs};
    const int result = waitUntilStopped(server);
    gOwnerAllocateText = nullptr;
    gOwnerFreeText = nullptr;
    gOwnerShutdown = nullptr;
    gProxyHeap.reset();
    return result;
}

int runStringClient(const char* const proxyEndpoint, const char* const heapName)
{
    gClientHeap = std::make_unique<mpcabi::heap::ClientHeap>(heapName);
    Rpc::Remote proxy = Rpc::connect(
        proxyEndpoint,
        mpcabi::UseTypes<ReadmeStackString>{});
    foo = proxy.get<ReadmeFoo>("foo");
    shutdown_proxy = proxy.get<ReadmeShutdown>("shutdown_proxy");

    const char* const heapTextValue = "arg: shared heap raw pointer";
    const std::size_t heapTextSize = std::strlen(heapTextValue);
    char* const heapText = static_cast<char*>(gClientHeap->malloc(heapTextSize + 1U));
    if (heapText == nullptr)
    {
        return EXIT_FAILURE;
    }
    std::memcpy(heapText, heapTextValue, heapTextSize + 1U);

    auto printLine =
        proxy.registerCallbackWithGuard<ReadmePrintLine>("ReadmePrintLine",
                                                         [](mpcabi::CallbackCall& call, const char* const text) noexcept
                                                         {
                                                             return client_print_line(call.resolveNullTerminated(text));
                                                         });

    const ReadmeStackString stackText = stackString("arg: shared stack copy");
    const int expected =
        checksum(stackText.data) + checksum(heapText) + checksum("callback: shared heap through reentrant callback");
    const int result = foo(stackText, heapText, printLine.get());
    gClientHeap->free(heapText);
    static_cast<void>(shutdown_proxy());

    foo = nullptr;
    shutdown_proxy = nullptr;
    gClientHeap.reset();
    return (result == expected) ? EXIT_SUCCESS : EXIT_FAILURE;
}

int main(const int argc, char** const argv)
{
    readme_example::configureProcess();
    try
    {
        if ((argc >= 3) && (std::strcmp(argv[1], "trivial-server") == 0))
        {
            return runTrivialServer(argv[2]);
        }
        if ((argc >= 3) && (std::strcmp(argv[1], "trivial-client") == 0))
        {
            return runTrivialClient(argv[2]);
        }
        if ((argc >= 4) && (std::strcmp(argv[1], "owner-server") == 0))
        {
            return runOwnerServer(argv[2], argv[3]);
        }
        if ((argc >= 5) && (std::strcmp(argv[1], "proxy-server") == 0))
        {
            return runProxyServer(argv[2], argv[3], argv[4]);
        }
        if ((argc >= 4) && (std::strcmp(argv[1], "string-client") == 0))
        {
            return runStringClient(argv[2], argv[3]);
        }
        return EXIT_FAILURE;
    }
    catch (const std::exception& exception)
    {
        std::fprintf(stderr, "readme peer failed: %s\n", exception.what());
        return EXIT_FAILURE;
    }
    catch (...)
    {
        std::fprintf(stderr, "readme peer failed: unknown exception\n");
        return EXIT_FAILURE;
    }
}
