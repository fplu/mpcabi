#include <chrono>
#include <cstring>
#include <gtest/gtest.h>
#include <limits>
#include <mpcabi/heap/c_api.h>
#include <mpcabi/rpc.hpp>
#include <string>
#include <thread>

namespace
{
    extern "C" int addOne(int value)
    {
        return value + 1;
    }

    class ServerThreadGuard final
    {
      public:
        explicit ServerThreadGuard(mpcabi::Server& server) : server_{server}, thread_{[this]() { server_.run(); }} {}

        ~ServerThreadGuard()
        {
            server_.requestStop();
            if (thread_.joinable())
            {
                thread_.join();
            }
        }

        ServerThreadGuard(const ServerThreadGuard&) = delete;
        ServerThreadGuard& operator=(const ServerThreadGuard&) = delete;

      private:
        mpcabi::Server& server_;
        std::thread thread_;
    };

    std::string uniqueName(const char* const suffix)
    {
        return std::string{"mpcabi_negative_"} + suffix + "_" +
               std::to_string(
                   static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    }
} // namespace

TEST(NegativeRpc, RejectsInvalidEndpointNamesWithoutBlocking)
{
    using Rpc = mpcabi::Rpc;
    Rpc::FunctionCollection functions{mpcabi::UseTypes<>{}};
    functions.bind("addOne", &addOne);

    EXPECT_THROW((Rpc::Server{nullptr, functions, mpcabi::StackBytes{8192U}}), mpcabi::TransportError);
    EXPECT_THROW((Rpc::Server{"invalid/name", functions, mpcabi::StackBytes{8192U}}), mpcabi::TransportError);
    EXPECT_THROW(static_cast<void>(Rpc::connect("invalid/name", mpcabi::UseTypes<>{})), mpcabi::TransportError);
}

TEST(NegativeRpc, RejectsUnsupportedQueueCapacities)
{
    using Rpc = mpcabi::Rpc;
    Rpc::FunctionCollection functions{mpcabi::UseTypes<>{}};
    functions.bind("addOne", &addOne);

    EXPECT_THROW((Rpc::Server{uniqueName("zero_queue").c_str(), functions, mpcabi::StackBytes{8192U},
                              mpcabi::QueueCapacity{0U}}),
                 mpcabi::RpcError);
    EXPECT_THROW((Rpc::Server{uniqueName("large_queue").c_str(), functions, mpcabi::StackBytes{8192U},
                              mpcabi::QueueCapacity{mpcabi::MaxQueueMessageCount + 1U}}),
                 mpcabi::RpcError);
}


TEST(NegativeRpc, RejectsZeroStackSizes)
{
    using Rpc = mpcabi::Rpc;
    Rpc::FunctionCollection functions{mpcabi::UseTypes<>{}};
    functions.bind("addOne", &addOne);

    EXPECT_THROW((mpcabi::Runtime{uniqueName("zero_runtime"), mpcabi::ChannelSide::Server, functions.registry(), 0U}),
                 mpcabi::RpcError);
    EXPECT_THROW((mpcabi::Listener{uniqueName("zero_listener").c_str(), mpcabi::DefaultQueueMessageCount, 0U}),
                 mpcabi::RpcError);
    EXPECT_THROW((Rpc::Server{uniqueName("zero_stack_server").c_str(), functions, mpcabi::StackBytes{0U}}),
                 mpcabi::RpcError);
}

TEST(NegativeRpc, RemoteGetAfterCloseThrows)
{
    using Rpc = mpcabi::Rpc;
    const std::string endpoint = uniqueName("closed_remote");
    Rpc::FunctionCollection functions{mpcabi::UseTypes<>{}};
    functions.bind("addOne", &addOne);
    Rpc::Server server{endpoint.c_str(), functions, mpcabi::StackBytes{8192U}};

    Rpc::Remote remote = Rpc::connect(endpoint.c_str(), mpcabi::UseTypes<>{});
    remote.close();
    EXPECT_THROW(remote.get<decltype(&addOne)>("addOne"), mpcabi::RpcError);
}

TEST(NegativeRpc, FunctionCollectionRejectsTooManyBindings)
{
    mpcabi::FunctionCollection functions{mpcabi::UseTypes<>{}};
    for (std::size_t index = 0U; index < mpcabi::MaxFunctionCount; ++index)
    {
        const std::string name = std::string{"fn_"} + std::to_string(index);
        functions.bind(name.c_str(), &addOne);
    }
    EXPECT_THROW(functions.bind("one_too_many", &addOne), mpcabi::RpcError);
}

TEST(NegativeRpc, FunctionCollectionRejectsTooLongNames)
{
    mpcabi::FunctionCollection functions{mpcabi::UseTypes<>{}};
    const std::string name(mpcabi::MaxFunctionNameBytes, 'x');
    EXPECT_THROW(functions.bind(name.c_str(), &addOne), mpcabi::RpcError);
}

TEST(NegativeCAbi, InvalidHeapHandlesReportInvalidArgument)
{
    mpcabi_clear_last_error();

    EXPECT_TRUE(mpcabi_heap_malloc(nullptr, 16U) == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_error_invalid_argument);
    EXPECT_TRUE(std::strlen(mpcabi_last_error_message()) > 0U);

    EXPECT_TRUE(mpcabi_heap_calloc(nullptr, 1U, 16U) == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_error_invalid_argument);

    mpcabi_heap_free(nullptr, nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_error_invalid_argument);

    EXPECT_EQ(mpcabi_heap_supports_raw_pointers(nullptr), 0);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_error_invalid_argument);

    EXPECT_EQ(static_cast<unsigned long long>(mpcabi_heap_fixed_base_address(nullptr)), 0ULL);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_error_invalid_argument);

    EXPECT_EQ(static_cast<unsigned long long>(mpcabi_heap_reserved_bytes(nullptr)), 0ULL);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_error_invalid_argument);

    EXPECT_EQ(mpcabi_heap_contains(nullptr, nullptr), 0);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_error_invalid_argument);
}

TEST(NegativeCAbi, InvalidHeapCreateAndOpenArgumentsClearOutHandles)
{
    mpcabi_heap_handle* handle =
        reinterpret_cast<mpcabi_heap_handle*>(static_cast<std::uintptr_t>(1U)); // NOLINT(performance-no-int-to-ptr)
    EXPECT_EQ(mpcabi_heap_create(uniqueName("bad_create").c_str(), 1024U, 1024U, 1U, &handle),
              mpcabi_heap_status_invalid_argument);
    EXPECT_TRUE(handle == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_error_invalid_argument);

    handle =
        reinterpret_cast<mpcabi_heap_handle*>(static_cast<std::uintptr_t>(1U)); // NOLINT(performance-no-int-to-ptr)
    EXPECT_EQ(mpcabi_heap_open_existing_server_heap("missing_heap", &handle), mpcabi_heap_status_os_error);
    EXPECT_TRUE(handle == nullptr);
    EXPECT_TRUE(mpcabi_last_error_code() != mpcabi_error_none);

    handle =
        reinterpret_cast<mpcabi_heap_handle*>(static_cast<std::uintptr_t>(1U)); // NOLINT(performance-no-int-to-ptr)
    EXPECT_EQ(mpcabi_heap_create_at(uniqueName("bad_create_at").c_str(), 8192U, 8192U, 1U, 0U, &handle),
              mpcabi_heap_status_invalid_argument);
    EXPECT_TRUE(handle == nullptr);

    handle =
        reinterpret_cast<mpcabi_heap_handle*>(static_cast<std::uintptr_t>(1U)); // NOLINT(performance-no-int-to-ptr)
    EXPECT_EQ(mpcabi_heap_open_existing_server_heap_at("missing_heap", 0U, &handle),
              mpcabi_heap_status_invalid_argument);
    EXPECT_TRUE(handle == nullptr);
}
