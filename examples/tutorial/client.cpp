// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The client of the tutorial: calls add, copies numbers to sum, gets squares back in its buffer, receives the
// callbacks of count and stops the server.

#include <cstddef>
#include <cstdio>
#include <mpcabi/rpc.hpp>
#include <string>

namespace
{
    namespace rpc = mpcabi::rpc;

    using OnNumber = void (*)(int number);
} // namespace

int main(const int argc, char** const argv)
{
    const char* const endpoint = (argc > 1) ? argv[1] : "mpcabi.tutorial";
    try
    {
        rpc::Client client = rpc::connect(endpoint);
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
    catch (const rpc::RpcError& error)
    {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    return 0;
}
