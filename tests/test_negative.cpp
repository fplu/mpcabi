#include <chrono>
#include <cstring>
#include <gtest/gtest.h>
#include <limits>
#include <mpcabi/c_api.h>
#include <mpcabi/rpc.hpp>
#include <mpcabi/rpc/detail/settings.hpp>
#include <string>

namespace
{
    namespace rpc = mpcabi::rpc;

    extern "C" int addOne(int value)
    {
        return value + 1;
    }

    std::string uniqueName(const char* const suffix)
    {
        return std::string{"mpcabi_negative_"} + suffix + "_" +
               std::to_string(
                   static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
                   1000000000ULL);
    }
} // namespace

TEST(NegativeRpc, RejectsInvalidEndpointNamesWithoutBlocking)
{
    rpc::FunctionCollection functions;
    functions.bind("addOne", &addOne);

    EXPECT_THROW((rpc::Server{nullptr, functions}), rpc::RpcError);
    EXPECT_THROW((rpc::Server{"invalid/name", functions}), rpc::RpcError);
    EXPECT_THROW(static_cast<void>(rpc::connect("invalid/name")), rpc::RpcError);
}

TEST(NegativeRpc, RejectsZeroStackSizes)
{
    rpc::FunctionCollection functions;
    functions.bind("addOne", &addOne);

    rpc::detail::ServerSettings settings{};
    settings.stackBytes = 0U;
    EXPECT_THROW(rpc::detail::validateServerSettings(settings), rpc::RpcError);
    rpc::ServerOptions options{};
    options.stackBytes = 0U;
    EXPECT_THROW((rpc::Server{uniqueName("zero_stack_server").c_str(), functions, options}), rpc::RpcError);
}

TEST(NegativeRpc, ClientGetAfterCloseThrows)
{
    const std::string endpoint = uniqueName("closed_client");
    rpc::FunctionCollection functions;
    functions.bind("addOne", &addOne);
    const rpc::Server server{endpoint.c_str(), functions};

    rpc::Client client = rpc::connect(endpoint.c_str());
    client.close();
    EXPECT_THROW(static_cast<void>(client.get<decltype(&addOne)>("addOne")), rpc::RpcError);
}

TEST(NegativeRpc, FunctionCollectionRejectsTooManyBindings)
{
    rpc::FunctionCollection functions;
    for (std::size_t index = 0U; index < rpc::MaxFunctionCount; ++index)
    {
        const std::string name = std::string{"fn_"} + std::to_string(index);
        functions.bind(name.c_str(), &addOne);
    }
    EXPECT_THROW(functions.bind("one_too_many", &addOne), rpc::RpcError);
}

TEST(NegativeRpc, FunctionCollectionRejectsTooLongNames)
{
    rpc::FunctionCollection functions;
    const std::string name(rpc::MaxFunctionNameBytes, 'x');
    EXPECT_THROW(functions.bind(name.c_str(), &addOne), rpc::RpcError);
}

TEST(NegativeCAbi, InvalidHeapHandlesReportInvalidArgument)
{
    mpcabi_last_error_clear();

    EXPECT_TRUE(mpcabi_heap_malloc(nullptr, 16U) == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_invalid_argument);
    EXPECT_TRUE(std::strlen(mpcabi_last_error_message()) > 0U);

    EXPECT_TRUE(mpcabi_heap_calloc(nullptr, 1U, 16U) == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_invalid_argument);

    EXPECT_EQ(mpcabi_heap_free(nullptr, nullptr), mpcabi_status_invalid_argument);

    int isOwner = 1;
    EXPECT_EQ(mpcabi_heap_is_owner(nullptr, &isOwner), mpcabi_status_invalid_argument);
    EXPECT_EQ(isOwner, 0);

    std::uintptr_t base = 1U;
    EXPECT_EQ(mpcabi_heap_base_address(nullptr, &base), mpcabi_status_invalid_argument);
    EXPECT_EQ(static_cast<unsigned long long>(base), 0ULL);

    std::size_t reservedBytes = 1U;
    EXPECT_EQ(mpcabi_heap_reserved_bytes(nullptr, &reservedBytes), mpcabi_status_invalid_argument);
    EXPECT_EQ(static_cast<unsigned long long>(reservedBytes), 0ULL);

    int contains = 1;
    EXPECT_EQ(mpcabi_heap_contains(nullptr, nullptr, &contains), mpcabi_status_invalid_argument);
    EXPECT_EQ(contains, 0);
}

TEST(NegativeCAbi, InvalidHeapCreateAndOpenArgumentsClearOutHandles)
{
    mpcabi_heap_handle* handle =
        reinterpret_cast<mpcabi_heap_handle*>(static_cast<std::uintptr_t>(1U)); // NOLINT(performance-no-int-to-ptr)
    EXPECT_EQ(mpcabi_heap_create(uniqueName("bad_create").c_str(), 1024U, 1024U, 1U, nullptr, &handle),
              mpcabi_status_invalid_argument);
    EXPECT_TRUE(handle == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_invalid_argument);

    handle =
        reinterpret_cast<mpcabi_heap_handle*>(static_cast<std::uintptr_t>(1U)); // NOLINT(performance-no-int-to-ptr)
    EXPECT_EQ(mpcabi_heap_open("missing_heap", nullptr, &handle), mpcabi_status_os_error);
    EXPECT_TRUE(handle == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_os_error);

    // A base that is not a multiple of mpcabi_heap_base_alignment().
    mpcabi_heap_options options;
    EXPECT_EQ(mpcabi_heap_options_init(&options, sizeof options), mpcabi_status_ok);
    options.fixed_base_address = 1U;
    handle =
        reinterpret_cast<mpcabi_heap_handle*>(static_cast<std::uintptr_t>(1U)); // NOLINT(performance-no-int-to-ptr)
    EXPECT_EQ(mpcabi_heap_create(uniqueName("bad_base").c_str(), 8192U, 8192U, 1U, &options, &handle),
              mpcabi_status_invalid_argument);
    EXPECT_TRUE(handle == nullptr);

    options.fixed_base_address = 0U;
    options.reserved = 1U;
    handle =
        reinterpret_cast<mpcabi_heap_handle*>(static_cast<std::uintptr_t>(1U)); // NOLINT(performance-no-int-to-ptr)
    EXPECT_EQ(mpcabi_heap_open("missing_heap", &options, &handle), mpcabi_status_invalid_argument);
    EXPECT_TRUE(handle == nullptr);
}
