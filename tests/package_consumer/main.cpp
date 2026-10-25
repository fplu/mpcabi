// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Uses the package from C++: the C heap and last-error functions, an RPC error thrown inside the library, and the C99
// translation unit.

#include <chrono>
#include <cstdio>
#include <mpcabi.hpp>
#include <mpcabi/c_api.h>

extern "C" int mpcabi_consumer_c_check(void);

int main()
{
    mpcabi_heap_handle* heap = nullptr;
    mpcabi_last_error_clear();
    if (mpcabi_heap_create(nullptr, 0, 0, 0, nullptr, &heap) != mpcabi_status_invalid_argument ||
        mpcabi_last_error_code() != mpcabi_status_invalid_argument)
    {
        std::puts("mpcabi_heap_create did not report invalid_argument");
        return 1;
    }

    mpcabi::rpc::ConnectOptions options{};
    options.handshakeTimeout = std::chrono::milliseconds(1);
    try
    {
        static_cast<void>(mpcabi::rpc::connect("mpcabi-package-consumer-no-server", options));
    }
    catch (const mpcabi::rpc::RpcError&)
    {
        return mpcabi_consumer_c_check();
    }
    std::puts("connect succeeded without a server");
    return 1;
}
