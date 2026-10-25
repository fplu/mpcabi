// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Build-level contracts: failure codes against the C status values, the last error through both APIs, version()
// against the macros and the C functions, the pinned signature fingerprints and callback type ids, and IpcTypeTraits
// and CallbackPolicy specialized in namespace mpcabi::rpc.

#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <mpcabi/c_api/library.h>
#include <mpcabi/c_api/status.h>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc/callback.hpp>
#include <mpcabi/rpc/detail/fingerprint.hpp>
#include <mpcabi/rpc/detail/stack.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <mpcabi/version.hpp>

namespace
{
    /// A temperature that travels in tenths of a degree, through a Custom adapter.
    struct Celsius final
    {
        double degrees;
    };

    using Probe = int (*)(int) noexcept;
} // namespace

namespace mpcabi::rpc
{
    template <>
    struct IpcTypeTraits<Celsius>
    {
        static constexpr TransferKind Kind = TransferKind::Custom;

        struct Adapter final
        {
            static void writeArgument(CallWriter& writer, const Celsius& value)
            {
                writer.write(static_cast<std::int32_t>(value.degrees * 10.0));
            }

            static Celsius readArgument(CallReader& reader)
            {
                return Celsius{static_cast<double>(reader.read<std::int32_t>()) / 10.0};
            }
        };
    };

    template <>
    struct CallbackPolicy<Probe>
    {
        static int onFailure(LastErrorCode /*code*/, const char* /*message*/) noexcept
        {
            return -1;
        }
    };
} // namespace mpcabi::rpc

namespace
{
    using mpcabi::LastErrorCode;

    constexpr bool sameValue(const LastErrorCode code, const mpcabi_status status) noexcept
    {
        return static_cast<int>(code) == static_cast<int>(status);
    }

    static_assert(sameValue(LastErrorCode::None, mpcabi_status_ok), "None");
    static_assert(sameValue(LastErrorCode::InvalidArgument, mpcabi_status_invalid_argument), "InvalidArgument");
    static_assert(sameValue(LastErrorCode::Timeout, mpcabi_status_timeout), "Timeout");
    static_assert(sameValue(LastErrorCode::InvalidName, mpcabi_status_invalid_name), "InvalidName");
    static_assert(sameValue(LastErrorCode::ProtocolMismatch, mpcabi_status_protocol_mismatch), "ProtocolMismatch");
    static_assert(sameValue(LastErrorCode::Exhausted, mpcabi_status_exhausted), "Exhausted");
    static_assert(sameValue(LastErrorCode::OsError, mpcabi_status_os_error), "OsError");
    static_assert(sameValue(LastErrorCode::RuntimeError, mpcabi_status_runtime_error), "RuntimeError");
    static_assert(sameValue(LastErrorCode::Abandoned, mpcabi_status_abandoned), "Abandoned");
    static_assert(sameValue(LastErrorCode::Closed, mpcabi_status_closed), "Closed");
    static_assert(sameValue(LastErrorCode::Remote, mpcabi_status_remote_error), "Remote");

    namespace rd = mpcabi::rpc::detail;

    struct Pair final
    {
        int first;
        int second;
    };

    /// Celsius without its IpcTypeTraits specialization.
    struct Kelvin final
    {
        double degrees;
    };

    // Values of a 64-bit build. Only sizes, alignments and kinds enter a fingerprint, so every compiler of one data
    // model agrees.
    static_assert(rd::fingerprint<void (*)()>() == 0xeb318180466e54baULL, "void()");
    static_assert(rd::fingerprint<int (*)(int, int)>() == 0x981f878c7d9dac47ULL, "int(int, int)");
    static_assert(rd::fingerprint<double (*)(const char*, int (*)(int))>() == 0x95d9b4bcad1a5024ULL,
                  "double(const char*, int (*)(int))");

    // noexcept and cv-qualifiers do not count; a floating-point type does.
    static_assert(rd::fingerprint<int (*)(int, int) noexcept>() == rd::fingerprint<int (*)(int, int)>(), "noexcept");
    static_assert(rd::fingerprint<int (*)(int (*)(int) noexcept)>() == rd::fingerprint<int (*)(int (*)(int))>(),
                  "noexcept parameter");
    static_assert(rd::fingerprint<const Pair (*)(const char*)>() == rd::fingerprint<Pair (*)(char*)>(), "cv");
    static_assert(rd::fingerprint<int (*)(int, int)>() != rd::fingerprint<float (*)(float, float)>(), "float");

    // So does the TransferKind of IpcTypeTraits.
    static_assert(rd::fingerprint<void (*)(Celsius)>() != rd::fingerprint<void (*)(Kelvin)>(), "traits");

    // FNV-1a 64 test vectors.
    static_assert(rd::callbackTypeId("a") == 0xaf63dc4c8601ec8cULL, "a");
    static_assert(rd::callbackTypeId("foobar") == 0x85944171f73967e8ULL, "foobar");

    int codeOf(const LastErrorCode code) noexcept
    {
        return static_cast<int>(code);
    }
} // namespace

TEST(RpcBuild, OneLastErrorReadsTheSameThroughBothApis)
{
    mpcabi::detail::setLastError(LastErrorCode::Timeout, "connect timed out");
    EXPECT_EQ(codeOf(mpcabi::lastErrorCode()), codeOf(LastErrorCode::Timeout));
    EXPECT_EQ(static_cast<int>(mpcabi_last_error_code()), static_cast<int>(mpcabi_status_timeout));
    EXPECT_TRUE(std::strcmp(mpcabi::lastErrorMessage(), "connect timed out") == 0);
    EXPECT_TRUE(std::strcmp(mpcabi_last_error_message(), "connect timed out") == 0);

    mpcabi::clearLastError();
    EXPECT_EQ(codeOf(mpcabi::lastErrorCode()), codeOf(LastErrorCode::None));
    EXPECT_EQ(static_cast<int>(mpcabi_last_error_code()), static_cast<int>(mpcabi_status_ok));
    EXPECT_TRUE(std::strcmp(mpcabi::lastErrorMessage(), "") == 0);
    EXPECT_TRUE(std::strcmp(mpcabi_last_error_message(), "") == 0);
}

TEST(RpcBuild, VersionMatchesTheMacrosAndTheCApi)
{
    const mpcabi::VersionInfo info = mpcabi::version();
    EXPECT_EQ(info.major, static_cast<std::uint32_t>(MPCABI_VERSION_MAJOR));
    EXPECT_EQ(info.minor, static_cast<std::uint32_t>(MPCABI_VERSION_MINOR));
    EXPECT_EQ(info.patch, static_cast<std::uint32_t>(MPCABI_VERSION_PATCH));
    EXPECT_TRUE(std::strcmp(info.string, MPCABI_VERSION_STRING) == 0);
    EXPECT_TRUE(std::strcmp(info.string, mpcabi_version_string()) == 0);
    EXPECT_EQ(info.protocol, mpcabi::ProtocolVersion);
    EXPECT_EQ(info.protocol, mpcabi_protocol_version());
    EXPECT_EQ(mpcabi_version(), (info.major << 16U) | (info.minor << 8U) | info.patch);
}

TEST(RpcBuild, TraitsAndPoliciesSpecializeInTheRpcNamespace)
{
    mpcabi::rpc::detail::SharedStack stack{256U};
    mpcabi::rpc::CallWriter writer{stack, nullptr};
    mpcabi::rpc::writeArgument(writer, Celsius{21.5});
    EXPECT_EQ(stack.topBytes(), sizeof(std::int32_t));
    mpcabi::rpc::CallReader reader{stack, nullptr};
    EXPECT_TRUE(mpcabi::rpc::readArgument<Celsius>(reader).degrees == 21.5);

    EXPECT_EQ(mpcabi::rpc::CallbackPolicy<Probe>::onFailure(LastErrorCode::Closed, "closed"), -1);
    EXPECT_EQ(mpcabi::rpc::CallbackPolicy<int (*)(int)>::onFailure(LastErrorCode::Closed, "closed"), 0);
}
