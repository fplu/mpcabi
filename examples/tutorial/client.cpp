// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The client of the tutorial: calls add, copies numbers to sum, gets squares back in its buffer, passes numbers in the
// server's heap to sum_in_heap, receives the callbacks of count and stops the server.

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <mpcabi/heap.hpp>
#include <mpcabi/rpc.hpp>
#include <string>
#include <thread>
#include <vector>

namespace
{
    namespace rpc = mpcabi::rpc;

    using OnNumber = void (*)(int number);

    //! [wait-for-heap]
    // Opens heap `name`, trying again for up to 10 s, as connect() waits for its server: the heap does not exist until
    // the server has created it.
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
    //! [wait-for-heap]
} // namespace

int main(const int argc, char** const argv)
{
    const char* const endpoint = (argc > 1) ? argv[1] : "mpcabi.tutorial";
    try
    {
        //! [open-heap]
        // The server names its heap after its endpoint. The heap opens first: connect() maps objects where the system
        // chooses, and one of them could take the heap's address range.
        mpcabi::heap::ClientHeap heap = openHeap(endpoint);
        rpc::Client client = rpc::connect(endpoint);
        //! [open-heap]
        const auto add = client.get<int (*)(int, int)>("add");
        std::printf("40 + 2 = %d\n", add(40, 2));

        //! [sum]
        // sum(values, count) copies the count values into the call and passes the server their address.
        const auto sum = client.getManual<long long (*)(const int*, std::size_t)>(
            "sum", [](rpc::ManualCall<long long>& call, const int* const values, const std::size_t count)
            { return call.invoke(call.pushArray(values, count)); });
        const int numbers[] = {1, 2, 3, 4};
        std::printf("sum of 1 2 3 4 = %lld\n", sum(numbers, 4));
        //! [sum]

        //! [squares]
        // squares(buffer, count) reserves count numbers in the call; what the server writes there comes back to buffer.
        const auto squares = client.getManual<void (*)(int*, std::size_t)>(
            "squares", [](rpc::ManualCall<void>& call, int* const buffer, const std::size_t count)
            { call.invoke(call.pushOutput(buffer, count)); });
        int results[4] = {};
        squares(results, 4);
        std::printf("squares: %d %d %d %d\n", results[0], results[1], results[2], results[3]);
        //! [squares]

        //! [heap-block]
        // Four numbers in a block of the heap, where the server reads them at the same address.
        int* const block = static_cast<int*>(heap.malloc(4 * sizeof(int)));
        if (block == nullptr)
        {
            std::fprintf(stderr, "%s\n", mpcabi::lastErrorMessage());
            return 1;
        }
        for (int index = 0; index < 4; ++index)
        {
            block[index] = index + 1;
        }
        //! [heap-block]

        //! [heap-call]
        // The call carries the block's address and the count, not the numbers.
        const auto sumBlock = client.get<long long (*)(const int*, std::size_t)>("sum_in_heap");
        std::printf("sum of 1 2 3 4 in a heap block = %lld\n", sumBlock(block, 4));
        //! [heap-call]

        //! [heap-free]
        // sum_in_heap() has returned, so the server no longer reads the block.
        heap.free(block);
        //! [heap-free]

        //! [sum-in-heap]
        // A vector whose numbers lie in the heap, at the same address in both processes; it frees them when it ends.
        // heap() returns the SharedHeap that ClientHeap wraps, which the allocator takes.
        const mpcabi::heap::SharedHeapAllocator<int> allocator{heap.heap()};
        const std::vector<int, mpcabi::heap::SharedHeapAllocator<int>> heapNumbers({1, 2, 3, 4}, allocator);
        // An ordinary function pointer: the call carries the address and the count, never the numbers.
        const auto sumInHeap = client.get<long long (*)(const int*, std::size_t)>("sum_in_heap");
        std::printf("sum of 1 2 3 4 in the heap = %lld\n", sumInHeap(heapNumbers.data(), heapNumbers.size()));
        //! [sum-in-heap]

        //! [count]
        // The handler runs on this thread while count() runs in the server.
        std::string called;
        const rpc::CallbackGuard<OnNumber> onNumber = client.registerCallbackWithGuard<OnNumber>(
            "OnNumber", [&called](rpc::CallbackCall&, const int number) { called += ' ' + std::to_string(number); });
        client.get<void (*)(int, OnNumber)>("count")(3, onNumber.get());
        std::printf("count to 3:%s\n", called.c_str());
        //! [count]

        client.get<void (*)()>("stop")();
    }
    catch (const std::exception& error) // RpcError, or HeapError, which does not derive from it
    {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    return 0;
}
