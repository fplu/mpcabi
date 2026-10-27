// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// One executable, three roles. The owner creates a shared heap and allocates texts in it. The proxy, a client of the
// owner, serves measure_texts(): it reads a text of its caller in the heap and calls the caller back with a text that
// the owner allocated. The client calls measure_texts() through the proxy, then stops both servers.
// Usage: mpcabi_heap_proxy_peer owner|proxy|client [<prefix>]: the heap is <prefix>, the endpoints are <prefix>.owner
// and <prefix>.proxy, and the prefix is mpcabi.heap_proxy by default.

#include "ipc_traits.hpp"
#include "stop_signals.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mpcabi/heap.hpp>
#include <mpcabi/rpc.hpp>
#include <string>
#include <thread>

namespace
{
    namespace rpc = mpcabi::rpc;

    /// Stubs of HeapProxyPrintLine: registrations at once, within MPCABI_MAX_CALLBACK_SLOT_COUNT.
    constexpr std::size_t PrintLineStubs = (std::min)(rpc::MaxCallbackSlotCount, std::size_t{4U});

    constexpr char OwnerText[] = "a text that the owner allocated";
    constexpr char StackText[] = "a string copied into the call";
    constexpr char SharedText[] = "a string in the shared heap";

    struct Names final
    {
        std::string heap;
        std::string owner;
        std::string proxy;
    };

    /// The length of `text` when it lies in `heap` and ends in its segment; otherwise SIZE_MAX. The pointer comes from
    /// another process, and nothing else bounds the read.
    //! [text-length]
    std::size_t textLength(const mpcabi::heap::SharedHeap& heap, const char* const text) noexcept
    {
        if (!heap.contains(text))
        {
            return SIZE_MAX;
        }
        const std::uintptr_t offset =
            reinterpret_cast<std::uintptr_t>(text) - reinterpret_cast<std::uintptr_t>(heap.fixedBaseAddress());
        const std::size_t segmentEnd = ((offset / heap.segmentBytes()) + 1U) * heap.segmentBytes();
        const void* const end = std::memchr(text, '\0', segmentEnd - offset);
        return (end == nullptr) ? SIZE_MAX : static_cast<std::size_t>(static_cast<const char*>(end) - text);
    }
    //! [text-length]

    // Opens heap `name`, trying again for up to 10 s, as connect() waits for its server: the heap does not exist until
    // the owner has created it. Peers open it before they connect: connect() maps objects where the system chooses,
    // and one of them could take the heap's address range.
    mpcabi::heap::ClientHeap openHeap(const char* const name)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (true)
        {
            try
            {
                return mpcabi::heap::ClientHeap{name};
            }
            catch (const mpcabi::heap::HeapError&)
            {
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    throw;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{100});
            }
        }
    }

    // Set by main() before a Server starts.
    examples::StopSignals* gStopSignals = nullptr;
    mpcabi::heap::ServerHeap* gOwnerHeap = nullptr;

    // A copy of `text` in the heap; null when the heap has no room, since malloc returns null instead of throwing.
    char* allocate_text(const HeapProxyStackString text) noexcept
    {
        char* const copy = static_cast<char*>(gOwnerHeap->malloc(text.size + 1U));
        if (copy != nullptr)
        {
            std::memcpy(copy, text.data, text.size + 1U);
        }
        return copy;
    }

    //! [free-text]
    int free_text(char* const text) noexcept
    {
        // heap() returns the SharedHeap that ServerHeap wraps, which has contains().
        if (!gOwnerHeap->heap().contains(text))
        {
            return -1;
        }
        gOwnerHeap->free(text);
        return 0;
    }
    //! [free-text]

    int stop_owner() noexcept
    {
        gStopSignals->request();
        return 0;
    }

    // What the proxy calls on the owner, as noexcept pointers: a failed call returns null or 0 and leaves the failure
    // in the last error, so that no exception leaves measure_texts(), which is noexcept.
    using OwnerAllocateText = char* (*)(HeapProxyStackString text) noexcept;
    using OwnerFreeText = int (*)(char* text) noexcept;
    using OwnerStop = int (*)() noexcept;

    /// The proxy's connection to the owner and its view of the heap, from main() for the life of the proxy's Server.
    struct Proxy final
    {
        explicit Proxy(const Names& names)
            : heap{openHeap(names.heap.c_str())}, owner{rpc::connect(names.owner.c_str())},
              allocateText{owner.get<OwnerAllocateText>("allocate_text")},
              freeText{owner.get<OwnerFreeText>("free_text")}, stopOwner{owner.get<OwnerStop>("stop")}
        {
        }

        mpcabi::heap::ClientHeap heap;
        rpc::Client owner;
        OwnerAllocateText allocateText;
        OwnerFreeText freeText;
        OwnerStop stopOwner;
    };

    Proxy* gProxy = nullptr;

    int measure_texts(const HeapProxyStackString stackText, const char* const sharedText,
                      const HeapProxyPrintLine printLine) noexcept
    {
        // heap() returns the SharedHeap that ClientHeap wraps.
        const std::size_t sharedSize = textLength(gProxy->heap.heap(), sharedText);
        if (sharedSize == SIZE_MAX)
        {
            return HEAP_PROXY_BAD_TEXT;
        }
        mpcabi::clearLastError();
        char* const ownerText = gProxy->allocateText(HeapProxyStackString{OwnerText, sizeof OwnerText - 1U});
        if (ownerText == nullptr)
        {
            // Without a last error, the owner answered null: its heap is full.
            return (mpcabi::lastErrorCode() == mpcabi::LastErrorCode::None) ? HEAP_PROXY_HEAP_FULL
                                                                            : HEAP_PROXY_OWNER_FAILED;
        }
        // Runs on the client's thread that waits in this call; a failed call returns 0 and sets the last error.
        const int printed = printLine(ownerText);
        const bool callbackFailed = mpcabi::lastErrorCode() != mpcabi::LastErrorCode::None;
        static_cast<void>(gProxy->freeText(ownerText));
        return callbackFailed ? HEAP_PROXY_CALLBACK_FAILED : static_cast<int>(stackText.size + sharedSize) + printed;
    }

    int stop_proxy() noexcept
    {
        // Returns 0 also when the owner is gone: the policy value of a failed call.
        static_cast<void>(gProxy->stopOwner());
        gStopSignals->request();
        return 0;
    }

    //! [owner-main]
    int runOwner(const Names& names)
    {
        examples::StopSignals stopSignals; // before anything starts a thread
        gStopSignals = &stopSignals;
        // Sizes are multiples of the page size: 64 KiB is one for pages of up to 64 KiB.
        mpcabi::heap::ServerHeap heap{names.heap.c_str(), 256U << 10U, 64U << 10U, 4U};
        gOwnerHeap = &heap;
        rpc::FunctionCollection functions;
        functions.bind("allocate_text", &allocate_text);
        functions.bind("free_text", &free_text);
        functions.bind("stop", &stop_owner);
        rpc::Server server{names.owner.c_str(), functions};
        stopSignals.run(server);
        return EXIT_SUCCESS;
    }
    //! [owner-main]

    int runProxy(const Names& names)
    {
        examples::StopSignals stopSignals; // before connect() starts the threads of the Client
        gStopSignals = &stopSignals;
        Proxy proxy{names};
        gProxy = &proxy;
        rpc::FunctionCollection functions;
        functions.bind("measure_texts", &measure_texts);
        functions.bind("stop", &stop_proxy);
        rpc::ServerOptions options{};
        options.callbackStubs =
            rpc::CallbackStubs{rpc::CallbackStubSet<HeapProxyPrintLine, PrintLineStubs>{"HeapProxyPrintLine"}};
        rpc::Server server{names.proxy.c_str(), functions, options};
        stopSignals.run(server);
        return EXIT_SUCCESS;
    }

    int runClient(const Names& names)
    {
        mpcabi::heap::ClientHeap heap = openHeap(names.heap.c_str());
        // Waits for the proxy, which starts its Server once it opened the heap and connected to the owner.
        rpc::Client proxy = rpc::connect(names.proxy.c_str());
        const auto measureTexts = proxy.get<HeapProxyMeasureTexts>("measure_texts");
        const auto stop = proxy.get<HeapProxyStop>("stop");
        //! [client-block]
        // A text in the heap, which the proxy reads at the same address.
        char* const sharedText = static_cast<char*>(heap.malloc(sizeof SharedText));
        if (sharedText == nullptr)
        {
            std::fprintf(stderr, "%s\n", mpcabi::lastErrorMessage());
            return EXIT_FAILURE;
        }
        std::memcpy(sharedText, SharedText, sizeof SharedText);
        //! [client-block]
        int length = 0;
        {
            const rpc::CallbackGuard<HeapProxyPrintLine> printLine =
                proxy.registerCallbackWithGuard<HeapProxyPrintLine>(
                    "HeapProxyPrintLine",
                    [&heap](rpc::CallbackCall&, const char* const text)
                    {
                        // heap() returns the SharedHeap that ClientHeap wraps.
                        const std::size_t size = textLength(heap.heap(), text);
                        if (size == SIZE_MAX)
                        {
                            return -1;
                        }
                        std::printf("print_line: %.*s\n", static_cast<int>(size), text);
                        return static_cast<int>(size);
                    });
            length = measureTexts(HeapProxyStackString{StackText, sizeof StackText - 1U}, sharedText, printLine.get());
        }
        heap.free(sharedText);
        stop();
        std::printf("measure_texts returned %d\n", length);
        return (length >= 0) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
} // namespace

int main(const int argc, char** const argv)
{
    if ((argc != 2) && (argc != 3))
    {
        std::fprintf(stderr, "usage: mpcabi_heap_proxy_peer owner|proxy|client [<prefix>]\n");
        return EXIT_FAILURE;
    }
    const std::string role = argv[1];
    const std::string prefix = (argc == 3) ? argv[2] : "mpcabi.heap_proxy";
    const Names names{prefix, prefix + ".owner", prefix + ".proxy"};
    try
    {
        if (role == "owner")
        {
            return runOwner(names);
        }
        if (role == "proxy")
        {
            return runProxy(names);
        }
        if (role == "client")
        {
            return runClient(names);
        }
        std::fprintf(stderr, "unknown role %s\n", role.c_str());
    }
    catch (const rpc::RpcError& error)
    {
        std::fprintf(stderr, "heap_proxy %s failed with code %d: %s\n", role.c_str(), static_cast<int>(error.code()),
                     error.what());
    }
    catch (const std::exception& exception)
    {
        std::fprintf(stderr, "heap_proxy %s failed: %s\n", role.c_str(), exception.what());
    }
    return EXIT_FAILURE;
}
