// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// TypeRegistration and stub sets: the sets of two callback types that one init hook adds, noexcept and throwing
// callback types, wire names that do not depend on the order of registration, the table of a FunctionCollection, and
// RpcError when memory runs out in an rpc entry point. The operator new below serves the whole of mpcabi_rpc_tests,
// except with ThreadSanitizer, whose runtime keeps its own: the tests that need it are skipped there.

#include "support/sanitizer.hpp"
#include "support/transport_harness.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <iostream>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <new>
#include <string>
#include <utility>

namespace
{
    /// Allocations through operator new made by this thread while it counts them.
    thread_local std::size_t threadAllocations = 0U;

    /// True while this thread counts its allocations.
    thread_local bool countingAllocations = false;

    /// The next allocation of this thread of at least this many bytes fails with std::bad_alloc; 0 fails none.
    thread_local std::size_t failingAllocationBytes = 0U;

    /// Counts the allocations of the calling thread while it exists.
    class AllocationCount final
    {
      public:
        AllocationCount() noexcept
        {
            threadAllocations = 0U;
            countingAllocations = true;
        }

        ~AllocationCount()
        {
            countingAllocations = false;
        }

        AllocationCount(const AllocationCount&) = delete;
        AllocationCount& operator=(const AllocationCount&) = delete;

        std::size_t value() const noexcept
        {
            return threadAllocations;
        }
    };
} // namespace

// Every allocation of this test program goes through these, so a test can count those of one call or make one fail.
#if !defined(MPCABI_TEST_THREAD_SANITIZER_BUILD)
void* operator new(const std::size_t size)
{
    if ((failingAllocationBytes != 0U) && (size >= failingAllocationBytes))
    {
        failingAllocationBytes = 0U;
        throw std::bad_alloc{};
    }
    if (countingAllocations)
    {
        ++threadAllocations;
    }
    void* const memory = std::malloc((size == 0U) ? 1U : size);
    if (memory == nullptr)
    {
        throw std::bad_alloc{};
    }
    return memory;
}

// As the standard library defines it. Without it, a sanitizer's own nothrow form (std::stable_partition uses it)
// allocates what the operator delete below frees with free().
void* operator new(const std::size_t size, const std::nothrow_t&) noexcept
{
    try
    {
        return ::operator new(size);
    }
    catch (...)
    {
        return nullptr;
    }
}

// GCC 13 at -O3 inlines these into standard containers, then takes the free() of an operator new result for a
// mismatch, although the operator new above allocates with malloc().
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
void operator delete(void* const memory) noexcept
{
    std::free(memory);
}

// No const on the parameters: with it, Clang 21 does not take this for the usual sized operator delete, and libc++
// then refuses to call it.
void operator delete(void* memory, std::size_t size) noexcept
{
    static_cast<void>(size);
    std::free(memory);
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
#endif

namespace
{
    /// Parameters private to one callback type each.
    struct NarrowToken final
    {
        std::int32_t value;
    };

    struct WideToken final
    {
        std::int64_t value;
    };

    struct PlainToken final
    {
        std::int32_t value;
    };

    using RegistryNarrow = std::int32_t (*)(NarrowToken);
    using RegistryWide = std::int64_t (*)(WideToken);
    using RegistryPlain = std::int32_t (*)(PlainToken);
    using RegistryQuiet = std::int32_t (*)(PlainToken) noexcept;

    /// Its init hook adds stub sets of RegistryNarrow, RegistryWide and RegistryNarrow again.
    struct MixedCallbackTrait final
    {
    };
} // namespace

namespace mpcabi::rpc
{
    template <>
    struct IpcTypeTraits<MixedCallbackTrait>
    {
        // The type never travels.
        [[maybe_unused]] static constexpr TransferKind Kind = TransferKind::Value;

        static void init(TypeRegistration& types)
        {
            types.add(CallbackStubSet<RegistryNarrow, 1U>{"RegistryNarrow"});
            types.add(CallbackStubSet<RegistryWide, 1U>{"RegistryWide"});
            types.add(CallbackStubSet<RegistryNarrow, 2U>{"RegistryNarrow"});
        }
    };
} // namespace mpcabi::rpc

namespace
{
    namespace rpc = mpcabi::rpc;
    using mpcabi::LastErrorCode;
    using mpcabi::test::expectFailure;
    using mpcabi::test::ThrewRpcError;
    using mpcabi::test::thrownBy;

    std::int32_t fireNarrow(const RegistryNarrow callback, const std::int32_t value)
    {
        return callback(NarrowToken{value});
    }

    std::int64_t fireWide(const RegistryWide callback, const std::int64_t value)
    {
        return callback(WideToken{value});
    }

    std::int32_t firePlain(const RegistryPlain callback, const std::int32_t value)
    {
        return callback(PlainToken{value});
    }

    std::int32_t fireQuiet(const RegistryQuiet callback, const std::int32_t value)
    {
        return callback(PlainToken{value});
    }

    /// A Server whose collection runs the init hook of MixedCallbackTrait, with one stub of RegistryQuiet and one of
    /// RegistryPlain.
    struct RegistryServer final
    {
        explicit RegistryServer(const char* const prefix)
            : endpoint{mpcabi::test::uniqueEndpoint(prefix)}, server{endpoint.c_str(), functions(), options()}
        {
        }

        static rpc::FunctionCollection functions()
        {
            rpc::FunctionCollection result{rpc::UseTypes<MixedCallbackTrait>{}};
            result.bind("fireNarrow", &fireNarrow);
            result.bind("fireWide", &fireWide);
            result.bind("firePlain", &firePlain);
            result.bind("fireQuiet", &fireQuiet);
            return result;
        }

        static rpc::ServerOptions options()
        {
            rpc::ServerOptions result{};
            result.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<RegistryQuiet, 1U>{"RegistryQuiet"},
                                                      rpc::CallbackStubSet<RegistryPlain, 1U>{"RegistryPlain"}};
            return result;
        }

        std::string endpoint;
        rpc::Server server;
    };

    /// A handler of RegistryNarrow that adds `offset`.
    auto narrowHandler(const std::int32_t offset)
    {
        return [offset](rpc::CallbackCall& /*call*/, const NarrowToken token) { return token.value + offset; };
    }

    std::int64_t wideHandler(rpc::CallbackCall& /*call*/, const WideToken token)
    {
        return token.value + 3;
    }
} // namespace

TEST(TypeRegistration, KeepsConsecutiveDifferentCallbackSlotTypesSeparate)
{
    const RegistryServer server{"regmixed"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const RegistryNarrow first = client.registerCallback<RegistryNarrow>("RegistryNarrow", narrowHandler(1));
    const RegistryNarrow second = client.registerCallback<RegistryNarrow>("RegistryNarrow", narrowHandler(2));
    const RegistryWide wide = client.registerCallback<RegistryWide>("RegistryWide", &wideHandler);
    // The two sets of RegistryNarrow give it 2 stubs, and RegistryWide keeps its 1.
    expectFailure(
        thrownBy([&client]
                 { static_cast<void>(client.registerCallback<RegistryNarrow>("RegistryNarrow", narrowHandler(0))); }),
        ThrewRpcError, LastErrorCode::Exhausted, {"\"RegistryNarrow\"", "all 2 stubs"},
        "a third registration of RegistryNarrow");
    expectFailure(
        thrownBy([&client] { static_cast<void>(client.registerCallback<RegistryWide>("RegistryWide", &wideHandler)); }),
        ThrewRpcError, LastErrorCode::Exhausted, {"\"RegistryWide\"", "all 1 stub"},
        "a second registration of RegistryWide");
    const auto remoteNarrow = client.get<std::int32_t (*)(RegistryNarrow, std::int32_t)>("fireNarrow");
    EXPECT_EQ(remoteNarrow(first, 10), 11);
    EXPECT_EQ(remoteNarrow(second, 10), 12);
    EXPECT_EQ(client.get<std::int64_t (*)(RegistryWide, std::int64_t)>("fireWide")(wide, 10), 13);
    mpcabi::clearLastError();
}

TEST(TypeRegistration, KeepsNoexceptAndThrowingCallbackSignaturesSeparate)
{
    // One stub each: sharing a table, the second registration would find no stub free.
    const RegistryServer server{"regnoexcept"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const RegistryPlain plain = client.registerCallback<RegistryPlain>(
        "RegistryPlain", [](rpc::CallbackCall& /*call*/, const PlainToken token) { return token.value + 1; });
    const RegistryQuiet quiet = client.registerCallback<RegistryQuiet>(
        "RegistryQuiet", [](rpc::CallbackCall& /*call*/, const PlainToken token) { return token.value + 2; });
    EXPECT_EQ(client.get<std::int32_t (*)(RegistryPlain, std::int32_t)>("firePlain")(plain, 10), 11);
    EXPECT_EQ(client.get<std::int32_t (*)(RegistryQuiet, std::int32_t)>("fireQuiet")(quiet, 10), 12);
}

TEST(TypeRegistration, UsesExplicitCallbackNamesInsteadOfRegistrationOrder)
{
    // The server binds RegistryNarrow before RegistryWide; this client registers them the other way round.
    const RegistryServer server{"regorder"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    const RegistryWide wide = client.registerCallback<RegistryWide>("RegistryWide", &wideHandler);
    const RegistryNarrow narrow = client.registerCallback<RegistryNarrow>("RegistryNarrow", narrowHandler(1));
    EXPECT_EQ(client.get<std::int64_t (*)(RegistryWide, std::int64_t)>("fireWide")(wide, 1), 4);
    EXPECT_EQ(client.get<std::int32_t (*)(RegistryNarrow, std::int32_t)>("fireNarrow")(narrow, 1), 2);
}

namespace
{
    std::int32_t collectionFunction(const std::int32_t value)
    {
        return value + 5;
    }

    /// Allocations made by binding `name` in `collection`.
    std::size_t bindAllocations(rpc::FunctionCollection& collection, const char* const name)
    {
        const AllocationCount count{};
        collection.bind(name, &collectionFunction);
        return count.value();
    }
} // namespace

// A copy keeps the bindings. A move hands the whole table over, and the moved-from collection allocates a whole one at
// its next bind.
TEST(FunctionCollection, CopiesKeepTheBindingsAndMovesKeepTheWholeTable)
{
#if defined(MPCABI_TEST_THREAD_SANITIZER_BUILD)
    GTEST_SKIP() << "ThreadSanitizer keeps its own operator new, so allocations are not counted";
#endif
    rpc::FunctionCollection original;
    original.bind("first", &collectionFunction);
    rpc::FunctionCollection copy{original};
    rpc::FunctionCollection assigned;
    assigned = original;
    for (rpc::FunctionCollection* const collection : {&copy, &assigned})
    {
        EXPECT_THROW(collection->bind("first", &collectionFunction), rpc::RpcError);
    }

    rpc::FunctionCollection moved{std::move(original)};
    EXPECT_EQ(bindAllocations(moved, "second"), 0U);
    original.bind("first", &collectionFunction); // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
    EXPECT_EQ(bindAllocations(original, "second"), 0U);
    mpcabi::clearLastError();
}

namespace
{
    constexpr int ThrewNothing = 0;
    constexpr int ThrewRpcErrorExhausted = 1;
    constexpr int ThrewOtherRpcError = 2;
    constexpr int ThrewBadAlloc = 3;
    constexpr int ThrewSomethingElse = 4;

    /// What `construct` throws when the next allocation of this thread of 32 bytes or more fails. Smaller ones, such
    /// as the iterator-debugging proxies of MSVC Debug containers, pass.
    template <typename TConstruct>
    int thrownWhenAnAllocationFails(TConstruct construct)
    {
        int thrown = ThrewNothing;
        failingAllocationBytes = 32U;
        try
        {
            construct();
        }
        catch (const rpc::RpcError& error)
        {
            thrown = (error.code() == LastErrorCode::Exhausted) ? ThrewRpcErrorExhausted : ThrewOtherRpcError;
        }
        catch (const std::bad_alloc&)
        {
            thrown = ThrewBadAlloc;
        }
        catch (...)
        {
            thrown = ThrewSomethingElse;
        }
        failingAllocationBytes = 0U;
        return thrown;
    }
} // namespace

TEST(RpcAllocation, ServerAndConnectRaiseRpcError)
{
#if defined(MPCABI_TEST_THREAD_SANITIZER_BUILD)
    GTEST_SKIP() << "ThreadSanitizer keeps its own operator new, so no allocation can be made to fail";
#endif
#if defined(_WIN32) && MPCABI_SHARED
    std::cout << "the allocations of mpcabi.dll do not go through this executable's operator new\n";
#else
    const std::string endpoint = mpcabi::test::uniqueEndpoint("regalloc");
    const rpc::FunctionCollection functions;
    const rpc::ServerOptions serverOptions{};
    rpc::ConnectOptions connectOptions{};
    connectOptions.handshakeTimeout = std::chrono::milliseconds{0};
    EXPECT_EQ(thrownWhenAnAllocationFails([&endpoint, &functions, &serverOptions]
                                          { const rpc::Server server{endpoint.c_str(), functions, serverOptions}; }),
              ThrewRpcErrorExhausted);
    EXPECT_EQ(thrownWhenAnAllocationFails([&endpoint, &connectOptions]
                                          { static_cast<void>(rpc::connect(endpoint.c_str(), connectOptions)); }),
              ThrewRpcErrorExhausted);
    mpcabi::clearLastError();
#endif
}

namespace
{
    struct AllocationToken final
    {
        std::int32_t value;
    };

    using AllocationCallback = std::int32_t (*)(AllocationToken);

    /// A copy takes at least 32 bytes from the heap with every standard library, and the name is valid at the smallest
    /// MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES.
    constexpr char AllocationCallbackName[] = "AllocationCallbackTypeNameOf31B";
    static_assert(sizeof(AllocationCallbackName) == 32U, "31 characters and the terminator");

    /// Its init hook allocates before it declares AllocationCallback.
    struct AllocatingTrait final
    {
    };

    /// A heap for CallbackCall::resolve() that holds no address.
    struct EmptyHeap final
    {
        bool contains(const void* /*pointer*/) const noexcept
        {
            return false;
        }
    };
} // namespace

namespace mpcabi::rpc
{
    template <>
    struct IpcTypeTraits<AllocatingTrait>
    {
        // The type never travels.
        [[maybe_unused]] static constexpr TransferKind Kind = TransferKind::Value;

        static void init(TypeRegistration& types)
        {
            const std::string name{AllocationCallbackName};
            types.registerCallbackType<AllocationCallback>(name.c_str());
        }
    };
} // namespace mpcabi::rpc

// The rpc entry points defined in headers translate a failed allocation, theirs, an init hook's or that of an error
// message, as the compiled ones do.
TEST(RpcAllocation, HeaderEntryPointsRaiseRpcError)
{
#if defined(MPCABI_TEST_THREAD_SANITIZER_BUILD)
    GTEST_SKIP() << "ThreadSanitizer keeps its own operator new, so no allocation can be made to fail";
#endif
    EXPECT_EQ(thrownWhenAnAllocationFails(
                  []
                  {
                      rpc::TypeRegistration types;
                      types.registerCallbackType<AllocationCallback>(AllocationCallbackName);
                  }),
              ThrewRpcErrorExhausted);
    const rpc::CallbackStubSet<AllocationCallback, 1U> set{AllocationCallbackName};
    rpc::TypeRegistration declared;
    declared.registerCallbackType<AllocationCallback>(AllocationCallbackName);
    // The name is declared already, so the copy of the set allocates first.
    EXPECT_EQ(thrownWhenAnAllocationFails([&declared, &set] { declared.add(set); }), ThrewRpcErrorExhausted);
    EXPECT_EQ(thrownWhenAnAllocationFails(
                  [] { const rpc::CallbackStubSet<AllocationCallback, 1U> named{AllocationCallbackName}; }),
              ThrewRpcErrorExhausted);
    EXPECT_EQ(thrownWhenAnAllocationFails([&set] { const rpc::CallbackStubs stubs{set}; }), ThrewRpcErrorExhausted);
    EXPECT_EQ(
        thrownWhenAnAllocationFails([] { const rpc::FunctionCollection functions{rpc::UseTypes<AllocatingTrait>{}}; }),
        ThrewRpcErrorExhausted);
    rpc::ConnectOptions options{};
    options.handshakeTimeout = std::chrono::milliseconds{0};
    const std::string endpoint = mpcabi::test::uniqueEndpoint("reghooks");
    EXPECT_EQ(thrownWhenAnAllocationFails(
                  [&endpoint, &options]
                  { static_cast<void>(rpc::connect(endpoint.c_str(), options, rpc::UseTypes<AllocatingTrait>{})); }),
              ThrewRpcErrorExhausted);
    // The box of the handler is the first allocation, made before an empty Client reports Closed.
    rpc::Client empty;
    const std::array<std::int64_t, 8> padding{};
    EXPECT_EQ(thrownWhenAnAllocationFails(
                  [&empty, &padding]
                  {
                      static_cast<void>(empty.registerCallback<AllocationCallback>(
                          AllocationCallbackName, [padding](rpc::CallbackCall& /*call*/, const AllocationToken token)
                          { return token.value + static_cast<std::int32_t>(padding[0]); }));
                  }),
              ThrewRpcErrorExhausted);

    // From here on, the message of the error is the first allocation.
    EXPECT_EQ(thrownWhenAnAllocationFails([&empty] { static_cast<void>(empty.stats()); }), ThrewRpcErrorExhausted);
    EXPECT_EQ(thrownWhenAnAllocationFails(
                  [&empty]
                  {
                      static_cast<void>(empty.registerCallback<AllocationCallback>(
                          AllocationCallbackName, AllocationCallback{nullptr},
                          [](rpc::CallbackCall& /*call*/, const AllocationToken token) { return token.value; }));
                  }),
              ThrewRpcErrorExhausted);
    EXPECT_EQ(thrownWhenAnAllocationFails(
                  [] { static_cast<void>(rpc::currentStackPointer(rpc::RemoteStackAddress<char>{0U, 1U})); }),
              ThrewRpcErrorExhausted);
    EXPECT_EQ(
        thrownWhenAnAllocationFails([] { static_cast<void>(rpc::currentCString(rpc::RemoteStackAddress<char>{})); }),
        ThrewRpcErrorExhausted);
    rpc::FunctionCollection functions;
    EXPECT_EQ(thrownWhenAnAllocationFails([&functions] { functions.bind("__mpcabi_bound", &collectionFunction); }),
              ThrewRpcErrorExhausted);

    const RegistryServer server{"regmessage"};
    rpc::Client client = rpc::connect(server.endpoint.c_str());
    {
        rpc::ManualCall<std::int32_t> call{client, "firePlain"};
        std::int32_t* const none = nullptr;
        const rpc::RemoteStackAddress<std::int32_t> outside{std::size_t{1U} << 30U, 1U};
        EXPECT_EQ(thrownWhenAnAllocationFails([&call] { static_cast<void>(call.pushCString(nullptr)); }),
                  ThrewRpcErrorExhausted);
        EXPECT_EQ(thrownWhenAnAllocationFails([&call, none] { static_cast<void>(call.pushArray(none, 1U)); }),
                  ThrewRpcErrorExhausted);
        EXPECT_EQ(thrownWhenAnAllocationFails([&call, none] { static_cast<void>(call.pushOutput(none, 1U)); }),
                  ThrewRpcErrorExhausted);
        EXPECT_EQ(thrownWhenAnAllocationFails([&call, outside] { static_cast<void>(call.pointer(outside)); }),
                  ThrewRpcErrorExhausted);
        EXPECT_EQ(
            thrownWhenAnAllocationFails([&call] { static_cast<void>(call.resolveCallback(&collectionFunction)); }),
            ThrewRpcErrorExhausted);
    }
    int copyBuffer = ThrewNothing;
    int copyCString = ThrewNothing;
    int resolve = ThrewNothing;
    const RegistryPlain plain = client.registerCallback<RegistryPlain>(
        "RegistryPlain",
        [&copyBuffer, &copyCString, &resolve](rpc::CallbackCall& call, const PlainToken token)
        {
            copyBuffer =
                thrownWhenAnAllocationFails([&call, &token] { static_cast<void>(call.copyBuffer(&token, 1U)); });
            copyCString = thrownWhenAnAllocationFails([&call] { static_cast<void>(call.copyCString("text")); });
            resolve =
                thrownWhenAnAllocationFails([&call, &token] { static_cast<void>(call.resolve(&token, EmptyHeap{})); });
            return token.value;
        });
    EXPECT_EQ(client.get<std::int32_t (*)(RegistryPlain, std::int32_t)>("firePlain")(plain, 1), 1);
    EXPECT_EQ(copyBuffer, ThrewRpcErrorExhausted);
    EXPECT_EQ(copyCString, ThrewRpcErrorExhausted);
    EXPECT_EQ(resolve, ThrewRpcErrorExhausted);
    mpcabi::clearLastError();
}
