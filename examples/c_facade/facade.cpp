// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "facade.h"

#include <cstdint>
#include <cstdio>
#include <mpcabi/rpc.hpp>
#include <new>

// Everything the facade keeps lives in the handle, from facade_open() to facade_close().
struct facade_handle final
{
    mpcabi::rpc::Client client;

    /// Text of the last failure, cut to fit; "" after a success.
    char error[256];
};

namespace
{
    namespace rpc = mpcabi::rpc;

    using OnValue = void (*)(std::int32_t value);
    using Add = std::int64_t (*)(std::int32_t left, std::int32_t right);
    using Count = void (*)(std::int32_t count, OnValue onValue);

    /// Keeps `text` as the error of `handle`, unless it is null, and returns the status of `code`.
    int fail(facade_handle* const handle, const mpcabi::LastErrorCode code, const char* const text) noexcept
    {
        if (handle != nullptr)
        {
            static_cast<void>(std::snprintf(handle->error, sizeof handle->error, "%s", text));
        }
        return static_cast<int>(code);
    }

    //! [run]
    /// Runs `call` on `handle`: returns 0 and clears the error, or keeps the text of what `call` threw and returns
    /// its status. No exception leaves.
    template <typename TCall>
    int run(facade_handle* const handle, const TCall& call) noexcept
    {
        if (handle == nullptr)
        {
            return static_cast<int>(mpcabi::LastErrorCode::InvalidArgument);
        }
        try
        {
            call();
            handle->error[0] = '\0';
            return 0;
        }
        catch (const rpc::RpcError& error)
        {
            return fail(handle, error.code(), error.what());
        }
        catch (...)
        {
            return fail(handle, mpcabi::LastErrorCode::RuntimeError, "unknown exception");
        }
    }
    //! [run]
} // namespace

int facade_open(const char* const endpoint, facade_handle** const out_handle) noexcept
{
    if (out_handle == nullptr)
    {
        return static_cast<int>(mpcabi::LastErrorCode::InvalidArgument);
    }
    facade_handle* const handle = new (std::nothrow) facade_handle{};
    *out_handle = handle;
    if (handle == nullptr)
    {
        return static_cast<int>(mpcabi::LastErrorCode::Exhausted);
    }
    return run(handle, [handle, endpoint] { handle->client = rpc::connect(endpoint); });
}

int facade_add(facade_handle* const handle, const std::int32_t left, const std::int32_t right,
               std::int64_t* const out_sum) noexcept
{
    if (out_sum == nullptr)
    {
        return fail(handle, mpcabi::LastErrorCode::InvalidArgument, "out_sum is NULL");
    }
    *out_sum = 0;
    return run(handle, [handle, left, right, out_sum] { *out_sum = handle->client.get<Add>("add")(left, right); });
}

int facade_count(facade_handle* const handle, const std::int32_t count, const facade_on_value on_value,
                 void* const context) noexcept
{
    if (on_value == nullptr)
    {
        return fail(handle, mpcabi::LastErrorCode::InvalidArgument, "on_value is NULL");
    }
    return run(handle,
               [handle, count, on_value, context]
               {
                   // Registered for this call only, so the server cannot call on_value once it returned.
                   const rpc::CallbackGuard<OnValue> guard = handle->client.registerCallbackWithGuard<OnValue>(
                       "facade.OnValue",
                       [on_value, context](rpc::CallbackCall&, const std::int32_t value) { on_value(context, value); });
                   handle->client.get<Count>("count")(count, guard.get());
               });
}

const char* facade_error(const facade_handle* const handle) noexcept
{
    return (handle == nullptr) ? "the handle is NULL" : handle->error;
}

void facade_close(facade_handle* const handle) noexcept
{
    // The Client's destructor closes the connection and waits for its threads.
    delete handle;
}
