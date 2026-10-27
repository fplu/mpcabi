// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The server of the tutorial: the minimal server plus sum, which reads the caller's numbers, squares, which fills the
// caller's buffer, sum_in_heap, which reads numbers in a shared heap, and count, which calls the client back.

#include <cstddef>
#include <cstdio>
#include <exception>
#include <mpcabi/heap.hpp>
#include <mpcabi/rpc.hpp>
#include <mutex>
#include <stdexcept>

namespace
{
    namespace rpc = mpcabi::rpc;

    using OnNumber = void (*)(int number);

    std::mutex gMutex;
    rpc::Server* gServer = nullptr;
    bool gStopRequested = false;
    mpcabi::heap::ServerHeap* gHeap = nullptr; // set by main() before the Server starts

    int add(const int left, const int right)
    {
        return left + right;
    }

    // A client can call stop() before main() publishes the Server: publish() then applies the request.
    void stop()
    {
        const std::lock_guard<std::mutex> lock{gMutex};
        gStopRequested = true;
        if (gServer != nullptr)
        {
            gServer->requestStop();
        }
    }

    void publish(rpc::Server& server)
    {
        const std::lock_guard<std::mutex> lock{gMutex};
        gServer = &server;
        if (gStopRequested)
        {
            server.requestStop();
        }
    }

    //! [sum]
    // The numbers that the client copied into the call; currentStackPointer() checks that they lie inside it.
    long long sum(const rpc::RemoteStackAddress<int> numbers)
    {
        const int* const data = rpc::currentStackPointer(numbers);
        long long total = 0;
        for (std::size_t index = 0; index < numbers.count(); ++index)
        {
            total += data[index];
        }
        return total;
    }
    //! [sum]

    //! [squares]
    // Fills the client's buffer, which mpcabi copies back once this returns.
    void squares(const rpc::RemoteStackAddress<int> results)
    {
        int* const data = rpc::currentStackPointer(results);
        for (std::size_t index = 0; index < results.count(); ++index)
        {
            const int number = static_cast<int>(index) + 1;
            data[index] = number * number;
        }
    }
    //! [squares]

    //! [sum-in-heap]
    // Reads the numbers in place, in the heap where the client wrote them.
    long long sum_in_heap(const int* const numbers, const std::size_t count)
    {
        // The client chose both: check that the numbers fit in one block and lie in the heap. The sum checks no
        // value, so a client that changes them meanwhile changes only the result.
        // heap() returns the SharedHeap that ServerHeap wraps, which has contains().
        const mpcabi::heap::SharedHeap& heap = gHeap->heap();
        if ((count == 0U) || (count > heap.maxAllocationBytes() / sizeof(int)) || !heap.contains(numbers) ||
            !heap.contains(numbers + (count - 1U)))
        {
            throw std::invalid_argument{"the numbers do not lie in the heap"};
        }
        long long total = 0;
        for (std::size_t index = 0; index < count; ++index)
        {
            total += numbers[index];
        }
        return total;
    }
    //! [sum-in-heap]

    //! [count]
    // Calls the client's onNumber for 1 to last while the client waits in this call.
    void count(const int last, const OnNumber onNumber)
    {
        for (int number = 1; number <= last; ++number)
        {
            onNumber(number);
        }
    }
    //! [count]
} // namespace

int main(const int argc, char** const argv)
{
    const char* const endpoint = (argc > 1) ? argv[1] : "mpcabi.tutorial";
    try
    {
        //! [heap]
        // Before the Server, so that the heap exists for every client that connected. reservedBytes, 256 KiB, holds 4
        // segments of segmentBytes, 64 KiB, which the server adds as its allocations need them.
        mpcabi::heap::ServerHeap heap{endpoint, 256U << 10U, 64U << 10U};
        gHeap = &heap; // for sum_in_heap
        //! [heap]
        rpc::FunctionCollection functions;
        functions.bind("add", &add);
        functions.bind("stop", &stop);
        functions.bind("sum", &sum);
        functions.bind("squares", &squares);
        functions.bind("sum_in_heap", &sum_in_heap);
        functions.bind("count", &count);
        //! [callback-stubs]
        // One stub of OnNumber, so one OnNumber registration at a time across all clients.
        rpc::ServerOptions options{};
        options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnNumber, 1>{"OnNumber"}};
        rpc::Server server{endpoint, functions, options};
        //! [callback-stubs]
        publish(server);
        server.run();
    }
    catch (const std::exception& error) // RpcError, or HeapError, which does not derive from it
    {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    return 0;
}
