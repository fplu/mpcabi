// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Must not compile: get<T, TSlot>() was removed, and its static_assert says why (mpcabi_rpc_tslot_tests).

#include <mpcabi/rpc.hpp>

int main()
{
    mpcabi::rpc::Client client;
    const auto function = client.get<int (*)(int), 1U>("f");
    return (function == nullptr) ? 0 : 1;
}
