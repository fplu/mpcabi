// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The code of the error chapter of docs/getting-started.md: the failed calls of a C API report as its own errors do.

#include "../support/transport_harness.hpp"

#include <chrono>
#include <cstdio>
#include <gtest/gtest.h>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <stdexcept>
#include <string>

namespace
{
    // The status type of the C API.
    enum lib_status
    {
        LIB_OK = 0,
        LIB_INVALID = 1,
        LIB_DISCONNECTED = 2
    };
} // namespace

//! [gs-return-failure-value]
namespace mpcabi::rpc
{
    // A failed call reports LIB_DISCONNECTED.
    template <>
    struct FailureValue<lib_status>
    {
        static lib_status onFailure(LastErrorCode /*code*/) noexcept
        {
            return LIB_DISCONNECTED;
        }
    };
} // namespace mpcabi::rpc
//! [gs-return-failure-value]

namespace
{
    namespace rpc = mpcabi::rpc;

    // The functions of the C API, which the server runs; the client's pointers take their names.
    namespace library
    {
        mpcabi::test::Gate* gFlushGate = nullptr;

        lib_status lib_reset(const int device)
        {
            return (device >= 0) ? LIB_OK : LIB_INVALID;
        }

        // `status` is the room that the client's pushOutput() reserved in the call.
        int lib_temperature(const int device, const rpc::RemoteStackAddress<lib_status> status)
        {
            if (status.count() != 1U)
            {
                throw std::invalid_argument{"the call has no room for the status"};
            }
            *rpc::currentStackPointer(status) = LIB_OK;
            return 20 + device;
        }

        // Whether the wait worked; the job's own status goes into the room that the client reserved.
        lib_status lib_wait(const int /*job*/, const rpc::RemoteStackAddress<lib_status> jobStatus)
        {
            if (jobStatus.count() != 1U)
            {
                throw std::invalid_argument{"the call has no room for the job status"};
            }
            *rpc::currentStackPointer(jobStatus) = LIB_OK;
            return LIB_OK;
        }

        // A function that hangs: it returns once the test opens the gate.
        lib_status lib_flush(const int /*device*/)
        {
            static_cast<void>(gFlushGate->pass());
            return LIB_OK;
        }
    } // namespace library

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
            result.bind("lib_reset", &library::lib_reset);
            result.bind("lib_temperature", &library::lib_temperature);
            result.bind("lib_wait", &library::lib_wait);
            result.bind("lib_flush", &library::lib_flush);
            return result;
        }

        std::string endpoint;
        rpc::Server server;
    };
} // namespace

TEST(DocGettingStarted, FailedCallReturnsTheFailureValue)
{
    const LibServer lib{"dgs_return"};
    rpc::Client client = rpc::connect(lib.endpoint.c_str());
    //! [gs-return-call]
    const auto lib_reset = client.get<lib_status (*)(int device) noexcept>("lib_reset");
    const lib_status before = lib_reset(1); // LIB_OK, from the server
    client.close();                         // from here on, calls fail as when the server dies
    const lib_status after = lib_reset(1);  // LIB_DISCONNECTED, and mpcabi::lastErrorCode() is Closed
    //! [gs-return-call]
    EXPECT_EQ(before, LIB_OK);
    EXPECT_EQ(after, LIB_DISCONNECTED);
    EXPECT_TRUE(mpcabi::lastErrorCode() == mpcabi::LastErrorCode::Closed);
    mpcabi::clearLastError();
}

TEST(DocGettingStarted, StatusParameterReportsTheFailure)
{
    const LibServer lib{"dgs_param"};
    rpc::Client client = rpc::connect(lib.endpoint.c_str());
    //! [gs-param]
    // Reserves room for the status in the call; what the server writes there comes back to *status.
    const auto lib_temperature = client.getManual<int (*)(int device, lib_status* status) noexcept>(
        "lib_temperature", [](rpc::ManualCall<int>& call, const int device, lib_status* const status)
        { return call.invoke(device, call.pushOutput(status, 1U)); });
    //! [gs-param]
    lib_status served = LIB_DISCONNECTED;
    EXPECT_EQ(lib_temperature(3, &served), 23);
    EXPECT_EQ(served, LIB_OK);
    client.close(); // the next call fails with Closed, as after the server died
    //! [gs-param-read]
    lib_status status = LIB_OK;
    const int celsius = lib_temperature(3, &status);
    if (status == LIB_DISCONNECTED)
    {
        std::fprintf(stderr, "no temperature: %s\n", mpcabi::lastErrorMessage());
    }
    //! [gs-param-read]
    EXPECT_EQ(celsius, 0);
    EXPECT_EQ(status, LIB_DISCONNECTED);
    EXPECT_TRUE(mpcabi::lastErrorCode() == mpcabi::LastErrorCode::Closed);
    mpcabi::clearLastError();
}

TEST(DocGettingStarted, FailureReachesTheResultAndTheParameter)
{
    const LibServer lib{"dgs_both"};
    rpc::Client client = rpc::connect(lib.endpoint.c_str());
    //! [gs-both]
    // lib_wait() reserves one lib_status in the call; what the server writes there comes back to job_status.
    const auto lib_wait = client.getManual<lib_status (*)(int job, lib_status* job_status) noexcept>(
        "lib_wait", [](rpc::ManualCall<lib_status>& call, const int job, lib_status* const jobStatus)
        { return call.invoke(job, call.pushOutput(jobStatus, 1U)); });
    //! [gs-both]
    lib_status served = LIB_DISCONNECTED;
    EXPECT_EQ(lib_wait(7, &served), LIB_OK);
    EXPECT_EQ(served, LIB_OK);
    client.close(); // the next call fails, as it does once the server died
    //! [gs-both-failed]
    lib_status jobStatus = LIB_OK;
    const lib_status waited = lib_wait(7, &jobStatus); // LIB_DISCONNECTED, and so is jobStatus
    //! [gs-both-failed]
    EXPECT_EQ(waited, LIB_DISCONNECTED);
    EXPECT_EQ(jobStatus, LIB_DISCONNECTED);
    EXPECT_TRUE(mpcabi::lastErrorCode() == mpcabi::LastErrorCode::Closed);
    mpcabi::clearLastError();
}

TEST(DocGettingStarted, TimeoutEndsTheCallOfAServerThatHangs)
{
    mpcabi::test::Gate gate;
    library::gFlushGate = &gate;
    const LibServer lib{"dgs_timeout"};
    const mpcabi::test::OpenOnExit openGate{gate}; // lets lib_flush() return before the Server ends
    rpc::Client client = rpc::connect(lib.endpoint.c_str());
    //! [gs-timeout]
    // Without a reply within 100 ms, lib_flush() returns LIB_DISCONNECTED and closes the Client.
    using LibFlush = lib_status (*)(int device) noexcept;
    const LibFlush lib_flush = client.get<LibFlush>("lib_flush", std::chrono::milliseconds{100});
    const lib_status status = lib_flush(0);
    const bool timedOut = mpcabi::lastErrorCode() == mpcabi::LastErrorCode::Timeout;
    //! [gs-timeout]
    EXPECT_EQ(status, LIB_DISCONNECTED);
    EXPECT_TRUE(timedOut);
    EXPECT_FALSE(client.isOpen());
    // The server function runs on: it waits at the gate, which OpenOnExit opens.
    EXPECT_TRUE(gate.waitForArrivals(1, std::chrono::seconds{10}));
    mpcabi::clearLastError();
}
