// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Built against an mpcabi installed with -DMPCABI_MAX_FUNCTION_COUNT=8.

#include <cstddef>
#include <cstdio>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <mpcabi/thread/local_mutex.hpp>
#include <string>

static_assert(MPCABI_MAX_FUNCTION_COUNT == 8, "the configured MPCABI_MAX_FUNCTION_COUNT did not reach the consumer");
static_assert(mpcabi::rpc::MaxFunctionCount == 8U,
              "mpcabi::rpc::MaxFunctionCount does not follow MPCABI_MAX_FUNCTION_COUNT");

namespace
{
    extern "C" int addOne(const int value)
    {
        return value + 1;
    }
} // namespace

int main()
{
    // Compiled library code in the configuration namespace must link with this translation unit.
    mpcabi::thread::LocalMutex mutex{};
    mutex.lock();
    mutex.unlock();

    mpcabi::rpc::FunctionCollection functions;
    for (std::size_t index = 0U; index < mpcabi::rpc::MaxFunctionCount; ++index)
    {
        functions.bind(("f" + std::to_string(index)).c_str(), &addOne);
    }
    try
    {
        functions.bind(("f" + std::to_string(mpcabi::rpc::MaxFunctionCount)).c_str(), &addOne);
        std::puts("a function beyond MPCABI_MAX_FUNCTION_COUNT was bound");
        return 1;
    }
    catch (const mpcabi::rpc::RpcError& error)
    {
        if (error.code() != mpcabi::LastErrorCode::Exhausted)
        {
            std::printf("binding beyond MPCABI_MAX_FUNCTION_COUNT failed with code %d: %s\n",
                        static_cast<int>(error.code()), error.what());
            return 1;
        }
    }
    std::printf("MPCABI_MAX_FUNCTION_COUNT=8 takes effect (%s)\n", MPCABI_CONFIG_NAMESPACE_STRING);
    return 0;
}
