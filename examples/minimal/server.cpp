// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The server of the minimal example: serves add and stop on an endpoint until a client calls stop.

#include <cstdio>
#include <mpcabi/rpc.hpp>
#include <mutex>

//! [server-functions]
namespace
{
    std::mutex gMutex;
    mpcabi::rpc::Server* gServer = nullptr;
    bool gStopRequested = false;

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

    void publish(mpcabi::rpc::Server& server)
    {
        const std::lock_guard<std::mutex> lock{gMutex};
        gServer = &server;
        if (gStopRequested)
        {
            server.requestStop();
        }
    }
} // namespace
//! [server-functions]

int main(const int argc, char** const argv)
{
    const char* const endpoint = (argc > 1) ? argv[1] : "mpcabi.minimal";
    try
    {
        //! [server-main]
        mpcabi::rpc::FunctionCollection functions;
        functions.bind("add", &add);
        functions.bind("stop", &stop);
        mpcabi::rpc::Server server{endpoint, functions}; // clients can connect from here on
        publish(server);                                 // stop() calls requestStop() on it
        server.run(); // returns once the server stopped and every client disconnected
        //! [server-main]
    }
    catch (const mpcabi::rpc::RpcError& error)
    {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    return 0;
}
