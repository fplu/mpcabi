// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The client of the minimal example: calls add on the server of an endpoint, prints the result and stops the server.

#include <cstdio>
#include <mpcabi/rpc.hpp>

int main(const int argc, char** const argv)
{
    const char* const endpoint = (argc > 1) ? argv[1] : "mpcabi.minimal";
    //! [client-main]
    try
    {
        // Waits up to 10 s for the server to start.
        mpcabi::rpc::Client client = mpcabi::rpc::connect(endpoint);
        const auto add = client.get<int (*)(int, int)>("add");
        const auto stop = client.get<void (*)()>("stop");
        std::printf("40 + 2 = %d\n", add(40, 2)); // add() runs in the server process
        stop();
    }
    catch (const mpcabi::rpc::RpcError& error)
    {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    //! [client-main]
    return 0;
}
