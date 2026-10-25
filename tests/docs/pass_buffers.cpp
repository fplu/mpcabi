// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The code of docs/guides/pass-buffers.md.

#include "../support/transport_harness.hpp"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <gtest/gtest.h>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <string>
#include <vector>

namespace
{
    namespace rpc = mpcabi::rpc;

    //! [average-server]
    // The values that the client copied into the call; currentStackPointer() checks that they lie in its data.
    double average(const rpc::RemoteStackAddress<double> values)
    {
        const double* const data = rpc::currentStackPointer(values);
        double total = 0.0;
        for (std::size_t index = 0U; index < values.count(); ++index)
        {
            total += data[index];
        }
        return (values.count() == 0U) ? 0.0 : total / static_cast<double>(values.count());
    }
    //! [average-server]

    //! [scale-server]
    // Changes the values where the call carries them; the copy-back takes them to the client.
    void scale(const rpc::RemoteStackAddress<double> values, const double factor)
    {
        double* const data = rpc::currentStackPointer(values);
        for (std::size_t index = 0U; index < values.count(); ++index)
        {
            data[index] *= factor;
        }
    }
    //! [scale-server]

    //! [vowels-server]
    // currentCString() also checks that the string ends with its terminator inside the call's data.
    std::size_t count_vowels(const rpc::RemoteStackAddress<char> text)
    {
        std::size_t count = 0U;
        for (const char* letter = rpc::currentCString(text); *letter != '\0'; ++letter)
        {
            count += (std::strchr("aeiou", *letter) != nullptr) ? 1U : 0U;
        }
        return count;
    }
    //! [vowels-server]

    rpc::FunctionCollection functions()
    {
        rpc::FunctionCollection collection;
        collection.bind("average", &average);
        collection.bind("scale", &scale);
        collection.bind("count_vowels", &count_vowels);
        return collection;
    }

    rpc::ServerOptions largeStackOptions()
    {
        //! [stack-bytes]
        // Each argument stack and result stack of this server's calls holds 1 MiB instead of 64 KiB.
        rpc::ServerOptions options{};
        options.stackBytes = std::size_t{1} << 20U;
        //! [stack-bytes]
        return options;
    }

    double averageOf(rpc::Client& client, const std::vector<double>& numbers)
    {
        //! [average-client]
        // average(values, count) copies the values into the call and passes the server their address.
        const auto average = client.getManual<double (*)(const double*, std::size_t)>(
            "average", [](rpc::ManualCall<double>& call, const double* const values, const std::size_t count)
            { return call.invoke(call.pushArray(values, count)); });
        //! [average-client]
        return average(numbers.data(), numbers.size());
    }
} // namespace

TEST(DocPassBuffers, ServerReadsTheCopiedValues)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("dpb_input");
    const rpc::Server server{endpoint.c_str(), functions()};
    rpc::Client client = rpc::connect(endpoint.c_str());
    EXPECT_EQ(averageOf(client, {1.0, 2.0, 6.0}), 3.0);
}

TEST(DocPassBuffers, CopyBackReturnsTheChangedValues)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("dpb_scale");
    const rpc::Server server{endpoint.c_str(), functions()};
    rpc::Client client = rpc::connect(endpoint.c_str());
    //! [scale-client]
    // scale(values, count, factor) copies the values into the call and, once the call returned, back to values.
    const auto scale = client.getManual<void (*)(double*, std::size_t, double)>(
        "scale",
        [](rpc::ManualCall<void>& call, double* const values, const std::size_t count, const double factor)
        {
            const rpc::RemoteStackAddress<double> address = call.pushArray(values, count);
            call.writer().copyBackOnReturn(values, address);
            call.invoke(address, factor);
        });
    //! [scale-client]
    double values[] = {1.0, 2.0, 3.0};
    scale(values, 3U, 2.0);
    EXPECT_TRUE((values[0] == 2.0) && (values[1] == 4.0) && (values[2] == 6.0));
}

TEST(DocPassBuffers, CStringTravelsWithItsTerminator)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("dpb_text");
    const rpc::Server server{endpoint.c_str(), functions()};
    rpc::Client client = rpc::connect(endpoint.c_str());
    //! [vowels-client]
    const auto countVowels = client.getManual<std::size_t (*)(const char*)>(
        "count_vowels",
        [](rpc::ManualCall<std::size_t>& call, const char* const text) { return call.invoke(call.pushCString(text)); });
    //! [vowels-client]
    EXPECT_EQ(countVowels("shared memory"), 4U);
}

TEST(DocPassBuffers, ManualCallCallsOnceByName)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("dpb_manual");
    const rpc::Server server{endpoint.c_str(), functions()};
    rpc::Client client = rpc::connect(endpoint.c_str());
    const double values[] = {2.0, 4.0, 9.0};
    //! [manual-call]
    // One call, without a function object: push, then invoke.
    rpc::ManualCall<double> call{client, "average"};
    const double mean = call.invoke(call.pushArray(values, 3U));
    //! [manual-call]
    EXPECT_EQ(mean, 5.0);
}

TEST(DocPassBuffers, DataBeyondTheStackFailsUntilTheServerRaisesIt)
{
    // 160000 bytes, more than the default stack of 64 KiB.
    const std::vector<double> values(20000U, 1.0);
    {
        const std::string endpoint = mpcabi::test::uniqueEndpoint("dpb_small");
        const rpc::Server server{endpoint.c_str(), functions()};
        rpc::Client client = rpc::connect(endpoint.c_str());
        mpcabi::LastErrorCode code = mpcabi::LastErrorCode::None;
        try
        {
            static_cast<void>(averageOf(client, values));
        }
        catch (const rpc::StackError& error)
        {
            code = error.code();
        }
        EXPECT_TRUE(code == mpcabi::LastErrorCode::Exhausted);
    }
    if constexpr (rpc::MaxStackBytes < (std::size_t{1} << 20U))
    {
        std::printf("SKIPPED the 1 MiB stack of DocPassBuffers.DataBeyondTheStackFailsUntilTheServerRaisesIt: "
                    "MPCABI_MAX_STACK_BYTES is below 1 MiB\n");
    }
    else
    {
        const std::string endpoint = mpcabi::test::uniqueEndpoint("dpb_large");
        const rpc::Server server{endpoint.c_str(), functions(), largeStackOptions()};
        rpc::Client client = rpc::connect(endpoint.c_str());
        EXPECT_EQ(averageOf(client, values), 1.0);
        EXPECT_EQ(client.stats().stackBytes, std::size_t{1} << 20U);
    }
}
