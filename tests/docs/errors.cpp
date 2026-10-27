// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The code of docs/reference/errors.md.

#include "../support/transport_harness.hpp"

#include <cerrno>
#include <gtest/gtest.h>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <string>

//! [failure-value]
namespace
{
    // The status type of a C API: its functions return it or write it through a lib_status* parameter.
    enum lib_status
    {
        LIB_OK = 0,
        LIB_INVALID = 1,
        LIB_DISCONNECTED = 2
    };
} // namespace

namespace mpcabi::rpc
{
    // A failed call returns LIB_DISCONNECTED, and writes it through each non-null lib_status*.
    template <>
    struct FailureValue<lib_status>
    {
        static lib_status onFailure(LastErrorCode /*code*/) noexcept
        {
            return LIB_DISCONNECTED;
        }
    };
} // namespace mpcabi::rpc
//! [failure-value]

namespace
{
    namespace rpc = mpcabi::rpc;

    using lib_result = int;
    constexpr lib_result LIB_E_DISCONNECTED = -2;

    lib_status reset(const int device)
    {
        return (device >= 0) ? LIB_OK : LIB_INVALID;
    }

    // The server never reads `status`, an address in the caller.
    int count(const int device, lib_status* /*status*/)
    {
        return device * 2;
    }

    int seek(const int file, const int offset)
    {
        return file + offset;
    }

    lib_result openDevice(const int device, const int /*flags*/)
    {
        return device;
    }

    lib_result closeDevice(const int /*handle*/)
    {
        return 0;
    }

    /// A Server of the C API on a new endpoint whose name starts with `prefix`.
    struct LibServer final
    {
        explicit LibServer(const char* const prefix)
            : endpoint{mpcabi::test::uniqueEndpoint(prefix)}, server{endpoint.c_str(), functions()}
        {
        }

        static rpc::FunctionCollection functions()
        {
            rpc::FunctionCollection result;
            result.bind("lib_reset", &reset);
            result.bind("lib_count", &count);
            result.bind("lib_seek", &seek);
            result.bind("lib_open", &openDevice);
            result.bind("lib_close", &closeDevice);
            return result;
        }

        std::string endpoint;
        rpc::Server server;
    };
} // namespace

TEST(DocErrors, FailureValueReachesTheResultAndTheOutParameter)
{
    const LibServer lib{"der_value"};
    rpc::Client client = rpc::connect(lib.endpoint.c_str());
    const auto lib_reset = client.get<lib_status (*)(int) noexcept>("lib_reset");
    const auto lib_count = client.get<int (*)(int, lib_status*) noexcept>("lib_count");
    EXPECT_EQ(lib_reset(1), LIB_OK);
    client.close();
    lib_status status = LIB_OK;
    EXPECT_EQ(lib_reset(1), LIB_DISCONNECTED);
    EXPECT_EQ(lib_count(1, &status), 0);
    EXPECT_EQ(status, LIB_DISCONNECTED);
    EXPECT_TRUE(mpcabi::lastErrorCode() == mpcabi::LastErrorCode::Closed);
    mpcabi::clearLastError();
}

TEST(DocErrors, StandInSetsErrno)
{
    const LibServer lib{"der_errno"};
    rpc::Client client = rpc::connect(lib.endpoint.c_str());
    //! [stand-in]
    // lib_seek() returns the new position, or -1 with errno set.
    using LibSeek = int (*)(int file, int offset) noexcept;
    const LibSeek lib_seek = client.get<LibSeek>("lib_seek",
                                                 [](int, int) noexcept
                                                 {
                                                     errno = EIO;
                                                     return -1;
                                                 });
    //! [stand-in]
    EXPECT_EQ(lib_seek(3, 4), 7);
    client.close();
    errno = 0;
    EXPECT_EQ(lib_seek(3, 4), -1);
    EXPECT_EQ(errno, EIO);
    mpcabi::clearLastError();
}

TEST(DocErrors, OneStandInServesEverySignature)
{
    const LibServer lib{"der_shared"};
    rpc::Client client = rpc::connect(lib.endpoint.c_str());
    //! [shared-stand-in]
    // lib_result is an int, which other functions return too, so each function of the API takes the stand-in.
    constexpr auto disconnected = [](auto...) noexcept -> lib_result { return LIB_E_DISCONNECTED; };
    const auto lib_open = client.get<lib_result (*)(int device, int flags) noexcept>("lib_open", disconnected);
    const auto lib_close = client.get<lib_result (*)(int handle) noexcept>("lib_close", disconnected);
    //! [shared-stand-in]
    EXPECT_EQ(lib_open(5, 0), 5);
    client.close();
    EXPECT_EQ(lib_open(5, 0), LIB_E_DISCONNECTED);
    EXPECT_EQ(lib_close(5), LIB_E_DISCONNECTED);
    mpcabi::clearLastError();
}
