// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// A steady-state call allocates nothing. This executable replaces the global operator new and delete, which
// count the allocations of every thread of the process while a window is open. Sanitizers replace them too, so their
// builds count nothing.

#include "support/sanitizer.hpp"
#include "support/transport_harness.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/settings.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <new>
#include <string>

#if !defined(MPCABI_TEST_SANITIZER_BUILD)
#if defined(_MSC_VER)
#include <malloc.h>
#endif

namespace
{
    std::atomic<bool> gCounting{false};
    std::atomic<std::size_t> gAllocations{0U};

    void* counted(void* const memory) noexcept
    {
        if (gCounting.load(std::memory_order_relaxed))
        {
            gAllocations.fetch_add(1U, std::memory_order_relaxed);
        }
        return memory;
    }

    // operator new returns a distinct pointer for 0 bytes; malloc(0) may return null.
    void* allocate(const std::size_t bytes) noexcept
    {
        return counted(std::malloc(std::max<std::size_t>(bytes, 1U)));
    }

    void* allocateAligned(const std::size_t bytes, const std::align_val_t alignment) noexcept
    {
        const std::size_t size = std::max<std::size_t>(bytes, 1U);
        const std::size_t align = std::max(static_cast<std::size_t>(alignment), sizeof(void*));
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

TEST(TransportAlloc, SteadyStateCallsAllocateNothing)
{
#if defined(MPCABI_TEST_SANITIZER_BUILD)
    std::cout << "the sanitizer runtime replaces operator new, so allocations are not counted\n";
#else
    namespace rd = mpcabi::rpc::detail;
    // No watcher wakes up to probe its peer during the window.
    rd::ServerSettings serverSettings{};
    serverSettings.livenessPeriod = std::chrono::seconds{10};
    rd::ConnectSettings connectSettings{};
    connectSettings.livenessPeriod = std::chrono::seconds{10};
    // The handler allocates nothing either.
    const auto handler = std::make_shared<mpcabi::test::TestServerHandler>();
    handler->bind("add",
                  [](rd::IncomingRequest&, mpcabi::rpc::CallReader& in, mpcabi::rpc::CallWriter& out)
                  {
                      const int left = in.read<int>();
                      const int right = in.read<int>();
                      out.write(left + right);
                  });
    const std::string endpoint = mpcabi::test::uniqueEndpoint("alsteady");
    mpcabi::test::TestServer server{endpoint, serverSettings, handler};
    mpcabi::test::ClientHolder client{mpcabi::test::connectClient(endpoint, connectSettings)};
    for (int call = 0; call < 20; ++call)
    {
        static_cast<void>(mpcabi::test::invoke<int>(*client, "add", call, 1));
    }
    int sum = 0;
    gAllocations.store(0U);
    gCounting.store(true);
    for (int call = 0; call < 100; ++call)
    {
        sum += mpcabi::test::invoke<int>(*client, "add", call, 1);
    }
    gCounting.store(false);
    EXPECT_EQ(gAllocations.load(), 0U);
    EXPECT_EQ(sum, 5050);
#endif
}
