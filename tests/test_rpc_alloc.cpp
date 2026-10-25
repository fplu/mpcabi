// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// After warm-up, calls through a pointer of Client::get(), ManualCalls and callbacks that run nested in a call allocate
// nothing on the calling thread. This executable replaces the global operator new and delete,
// which count the allocations of the thread that opened its window. Sanitizers replace them too, so their builds count
// nothing.

#include "support/sanitizer.hpp"
#include "support/transport_harness.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <iostream>
#include <mpcabi/rpc.hpp>
#include <new>
#include <string>

#if !defined(MPCABI_TEST_SANITIZER_BUILD)
#if defined(_MSC_VER)
#include <malloc.h>
#endif

namespace
{
    std::int32_t add(const std::int32_t left, const std::int32_t right)
    {
        return left + right;
    }

    thread_local bool tCounting = false;
    thread_local std::size_t tAllocations = 0U;

    void* counted(void* const memory) noexcept
    {
        if (tCounting)
        {
            ++tAllocations;
        }
        return memory;
    }

    // operator new returns a distinct pointer for 0 bytes; malloc(0) may return null.
    void* allocate(const std::size_t bytes) noexcept
    {
        return counted(std::malloc((std::max<std::size_t>)(bytes, 1U)));
    }

    void* allocateAligned(const std::size_t bytes, const std::align_val_t alignment) noexcept
    {
        const std::size_t size = (std::max<std::size_t>)(bytes, 1U);
        const std::size_t align = (std::max)(static_cast<std::size_t>(alignment), sizeof(void*));
#if defined(_MSC_VER)
        return counted(::_aligned_malloc(size, align));
#else
        void* memory = nullptr;
        return counted((::posix_memalign(&memory, align, size) == 0) ? memory : nullptr);
#endif
    }

    void releaseAligned(void* const memory) noexcept
    {
#if defined(_MSC_VER)
        ::_aligned_free(memory);
#else
        std::free(memory);
#endif
    }

    void* orThrow(void* const memory)
    {
        if (memory == nullptr)
        {
            throw std::bad_alloc{};
        }
        return memory;
    }
} // namespace

void* operator new(const std::size_t bytes)
{
    return orThrow(allocate(bytes));
}

void* operator new[](const std::size_t bytes)
{
    return orThrow(allocate(bytes));
}

void* operator new(const std::size_t bytes, const std::nothrow_t&) noexcept
{
    return allocate(bytes);
}

void* operator new[](const std::size_t bytes, const std::nothrow_t&) noexcept
{
    return allocate(bytes);
}

void* operator new(const std::size_t bytes, const std::align_val_t alignment)
{
    return orThrow(allocateAligned(bytes, alignment));
}

void* operator new[](const std::size_t bytes, const std::align_val_t alignment)
{
    return orThrow(allocateAligned(bytes, alignment));
}

void* operator new(const std::size_t bytes, const std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    return allocateAligned(bytes, alignment);
}

void* operator new[](const std::size_t bytes, const std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    return allocateAligned(bytes, alignment);
}

void operator delete(void* const memory) noexcept
{
    std::free(memory);
}

void operator delete[](void* const memory) noexcept
{
    std::free(memory);
}

void operator delete(void* const memory, std::size_t) noexcept
{
    std::free(memory);
}

void operator delete[](void* const memory, std::size_t) noexcept
{
    std::free(memory);
}

void operator delete(void* const memory, const std::nothrow_t&) noexcept
{
    std::free(memory);
}

void operator delete[](void* const memory, const std::nothrow_t&) noexcept
{
    std::free(memory);
}

void operator delete(void* const memory, std::align_val_t) noexcept
{
    releaseAligned(memory);
}

void operator delete[](void* const memory, std::align_val_t) noexcept
{
    releaseAligned(memory);
}

void operator delete(void* const memory, std::size_t, std::align_val_t) noexcept
{
    releaseAligned(memory);
}

void operator delete[](void* const memory, std::size_t, std::align_val_t) noexcept
{
    releaseAligned(memory);
}

void operator delete(void* const memory, std::align_val_t, const std::nothrow_t&) noexcept
{
    releaseAligned(memory);
}

void operator delete[](void* const memory, std::align_val_t, const std::nothrow_t&) noexcept
{
    releaseAligned(memory);
}
#endif

TEST(RpcAlloc, SteadyStateCallsAllocateNothing)
{
#if defined(MPCABI_TEST_SANITIZER_BUILD)
    std::cout << "the sanitizer runtime replaces operator new, so allocations are not counted\n";
#else
    namespace rpc = mpcabi::rpc;
    const std::string endpoint = mpcabi::test::uniqueEndpoint("alrpc");
    rpc::FunctionCollection functions;
    functions.bind("add", &add);
    const rpc::Server server{endpoint.c_str(), functions};
    rpc::Client client = rpc::connect(endpoint.c_str());
    const auto remoteAdd = client.get<std::int32_t (*)(std::int32_t, std::int32_t)>("add");
    const auto manualAdd = [&client](const std::int32_t value)
    {
        rpc::ManualCall<std::int32_t> call{client, "add"};
        return call.invoke(value, std::int32_t{1});
    };
    tCounting = true;
    std::int32_t sum = remoteAdd(1, 1) + manualAdd(1);
    tCounting = false;
    // The first calls create the thread's link and stacks, which the counter sees unless they happen in mpcabi.dll:
    // this executable's operator new does not serve a DLL.
#if !(defined(_WIN32) && MPCABI_SHARED)
    EXPECT_TRUE(tAllocations > 0U);
#endif
    tAllocations = 0U;
    tCounting = true;
    for (std::int32_t call = 0; call < 20; ++call)
    {
        sum += remoteAdd(call, 1);
        sum += manualAdd(call);
    }
    tCounting = false;
    EXPECT_EQ(tAllocations, 0U);
    EXPECT_EQ(sum, 424);
#endif
}

#if !defined(MPCABI_TEST_SANITIZER_BUILD)
namespace
{
    struct AllocToken final
    {
        std::int32_t value;
    };

    using OnAlloc = std::int32_t (*)(AllocToken);

    std::int32_t fireAlloc(const OnAlloc callback, const std::int32_t value)
    {
        return callback(AllocToken{value});
    }
} // namespace
#endif

TEST(RpcAlloc, SynchronousCallbacksAllocateNothing)
{
#if defined(MPCABI_TEST_SANITIZER_BUILD)
    std::cout << "the sanitizer runtime replaces operator new, so allocations are not counted\n";
#else
    namespace rpc = mpcabi::rpc;
    const std::string endpoint = mpcabi::test::uniqueEndpoint("alcallback");
    rpc::FunctionCollection functions;
    functions.bind("fireAlloc", &fireAlloc);
    rpc::ServerOptions options{};
    options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnAlloc, 1U>{"OnAlloc"}};
    const rpc::Server server{endpoint.c_str(), functions, options};
    rpc::Client client = rpc::connect(endpoint.c_str());
    const OnAlloc callback = client.registerCallback<OnAlloc>("OnAlloc", [](rpc::CallbackCall&, const AllocToken token)
                                                              { return token.value; });
    const auto remoteFire = client.get<std::int32_t (*)(OnAlloc, std::int32_t)>("fireAlloc");
    // The first call creates the thread's link and the stacks of the handler's nested request.
    std::int32_t sum = remoteFire(callback, 1);
    tAllocations = 0U;
    tCounting = true;
    for (std::int32_t call = 0; call < 20; ++call)
    {
        sum += remoteFire(callback, call);
    }
    tCounting = false;
    EXPECT_EQ(tAllocations, 0U);
    EXPECT_EQ(sum, 191);
#endif
}
