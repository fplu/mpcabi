// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "plugin.hpp"

#include <cstdint>
#include <mpcabi/rpc.hpp>

namespace mpcabi::test::plugin
{
    Nested registerNestedHandler(mpcabi::rpc::Client& client, std::uint64_t* const serverThread)
    {
        // The trampoline pools of this library are its own; the nested call must find the outer call's link anyway.
        const auto threadId = client.get<std::uint64_t (*)()>("threadId");
        return client.registerCallback<Nested>("plugin.Nested", [threadId, serverThread](mpcabi::rpc::CallbackCall&)
                                               { *serverThread = threadId(); });
    }

    std::int32_t callMissingFunction(mpcabi::rpc::Client& client)
    {
        return client.get<std::int32_t (*)(std::int32_t) noexcept>("missing")(1);
    }

    mpcabi::rpc::CallbackStubs callbackStubs()
    {
        return mpcabi::rpc::CallbackStubs{mpcabi::rpc::CallbackStubSet<Callback, 4U>{"plugin.Callback"}};
    }

    int fire(const Callback callback, const int value)
    {
        return callback(value);
    }
} // namespace mpcabi::test::plugin
