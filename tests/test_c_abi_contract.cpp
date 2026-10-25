// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The C API's contract, checked without the fault backend, so the suite never skips: values, types and signatures
// (CAbiContract), and the argument checks that fail before anything is reserved (CAbiValidation).

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <limits>
#include <mpcabi/c_api.h>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/heap/error.hpp>
#include <mpcabi/heap/limits.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <string>
#include <type_traits>
#include <utility>

/// test_c_abi_contract_c99.c: the number of C API functions it reached through pointers of their exact types, or -1
/// when a call from C did not return what the headers promise.
extern "C" int mpcabi_c99_check(void);

namespace
{
    template <typename T, typename = void>
    struct IsComplete : std::false_type
    {
    };

    template <typename T>
    struct IsComplete<T, decltype(static_cast<void>(sizeof(T)))> : std::true_type
    {
    };

    constexpr bool sameValue(const mpcabi::LastErrorCode code, const mpcabi_status status) noexcept
    {
        return static_cast<int>(code) == static_cast<int>(status);
    }

    using StatusOfThread = mpcabi_status(MPCABI_CALL*)(void) noexcept;
    using Text = const char*(MPCABI_CALL*)(void) noexcept;
    using Action = void(MPCABI_CALL*)(void) noexcept;
    using Number = std::uint32_t(MPCABI_CALL*)(void) noexcept;
    using Limit = std::size_t(MPCABI_CALL*)(void) noexcept;
    using StatusName = const char*(MPCABI_CALL*)(mpcabi_status) noexcept;
    using OptionsInit = mpcabi_status(MPCABI_CALL*)(mpcabi_heap_options*, std::size_t) noexcept;
    using Create = mpcabi_status(MPCABI_CALL*)(const char*, std::size_t, std::size_t, std::size_t,
                                               const mpcabi_heap_options*, mpcabi_heap_handle**) noexcept;
    using Open = mpcabi_status(MPCABI_CALL*)(const char*, const mpcabi_heap_options*, mpcabi_heap_handle**) noexcept;
    using Close = mpcabi_status(MPCABI_CALL*)(mpcabi_heap_handle*) noexcept;
    using Alloc = mpcabi_status(MPCABI_CALL*)(mpcabi_heap_handle*, std::size_t, void**) noexcept;
    using AllocZeroed = mpcabi_status(MPCABI_CALL*)(mpcabi_heap_handle*, std::size_t, std::size_t, void**) noexcept;
    using Malloc = void*(MPCABI_CALL*)(mpcabi_heap_handle*, std::size_t) noexcept;
    using Calloc = void*(MPCABI_CALL*)(mpcabi_heap_handle*, std::size_t, std::size_t) noexcept;
    using Free = mpcabi_status(MPCABI_CALL*)(mpcabi_heap_handle*, void*) noexcept;
    using Contains = mpcabi_status(MPCABI_CALL*)(const mpcabi_heap_handle*, const void*, int*) noexcept;
    using FlagQuery = mpcabi_status(MPCABI_CALL*)(const mpcabi_heap_handle*, int*) noexcept;
    using AddressQuery = mpcabi_status(MPCABI_CALL*)(const mpcabi_heap_handle*, std::uintptr_t*) noexcept;
    using SizeQuery = mpcabi_status(MPCABI_CALL*)(const mpcabi_heap_handle*, std::size_t*) noexcept;

    /// A heap name no other test process uses.
    std::string uniqueName(const char* const suffix)
    {
        return std::string{"mpcabi.contract."} + suffix + "." +
               std::to_string(
                   static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
                   1000000000ULL);
    }

    /// A pointer that no call returns, to see that a failing call stores NULL.
    template <typename T>
    T* notNull() noexcept
    {
        return static_cast<T*>(mpcabi::detail::nonDereferenceableSentinel());
    }

    /// The options of a newer mpcabi: this library's structure, then fields it does not know.
    struct NewerOptions final
    {
        mpcabi_heap_options known;
        std::array<unsigned char, 24U> added;
    };
} // namespace

static_assert(sizeof(mpcabi_status) == 4U, "mpcabi_status is 32 bits wide");
static_assert(mpcabi_status_ok == 0, "mpcabi_status_ok");
static_assert(mpcabi_status_invalid_argument == 1, "mpcabi_status_invalid_argument");
static_assert(mpcabi_status_timeout == 2, "mpcabi_status_timeout");
static_assert(mpcabi_status_invalid_name == 3, "mpcabi_status_invalid_name");
static_assert(mpcabi_status_protocol_mismatch == 4, "mpcabi_status_protocol_mismatch");
static_assert(mpcabi_status_exhausted == 5, "mpcabi_status_exhausted");
static_assert(mpcabi_status_os_error == 6, "mpcabi_status_os_error");
static_assert(mpcabi_status_runtime_error == 7, "mpcabi_status_runtime_error");
static_assert(mpcabi_status_abandoned == 8, "mpcabi_status_abandoned");
static_assert(mpcabi_status_closed == 9, "mpcabi_status_closed");
static_assert(mpcabi_status_remote_error == 10, "mpcabi_status_remote_error");
static_assert(mpcabi_status_force_32bit == 0x7FFFFFFF, "mpcabi_status_force_32bit");

static_assert(sameValue(mpcabi::LastErrorCode::None, mpcabi_status_ok), "None");
static_assert(sameValue(mpcabi::LastErrorCode::InvalidArgument, mpcabi_status_invalid_argument), "InvalidArgument");
static_assert(sameValue(mpcabi::LastErrorCode::Timeout, mpcabi_status_timeout), "Timeout");
static_assert(sameValue(mpcabi::LastErrorCode::InvalidName, mpcabi_status_invalid_name), "InvalidName");
static_assert(sameValue(mpcabi::LastErrorCode::ProtocolMismatch, mpcabi_status_protocol_mismatch), "ProtocolMismatch");
static_assert(sameValue(mpcabi::LastErrorCode::Exhausted, mpcabi_status_exhausted), "Exhausted");
static_assert(sameValue(mpcabi::LastErrorCode::OsError, mpcabi_status_os_error), "OsError");
static_assert(sameValue(mpcabi::LastErrorCode::RuntimeError, mpcabi_status_runtime_error), "RuntimeError");
static_assert(sameValue(mpcabi::LastErrorCode::Abandoned, mpcabi_status_abandoned), "Abandoned");
static_assert(sameValue(mpcabi::LastErrorCode::Closed, mpcabi_status_closed), "Closed");
static_assert(sameValue(mpcabi::LastErrorCode::Remote, mpcabi_status_remote_error), "Remote");

static_assert(!IsComplete<mpcabi_heap_handle>::value, "mpcabi_heap_handle is opaque");
static_assert(IsComplete<mpcabi_heap_options>::value, "IsComplete sees a complete type");
static_assert(offsetof(mpcabi_heap_options, struct_size) == 0U, "struct_size comes first");
static_assert((sizeof(void*) != 8U) || (sizeof(mpcabi_heap_options) == 40U), "mpcabi_heap_options on 64-bit systems");

static_assert(std::is_same<decltype(&mpcabi_last_error_code), StatusOfThread>::value, "mpcabi_last_error_code");
static_assert(std::is_same<decltype(&mpcabi_last_error_message), Text>::value, "mpcabi_last_error_message");
static_assert(std::is_same<decltype(&mpcabi_last_error_clear), Action>::value, "mpcabi_last_error_clear");
static_assert(std::is_same<decltype(&mpcabi_status_string), StatusName>::value, "mpcabi_status_string");
static_assert(std::is_same<decltype(&mpcabi_version), Number>::value, "mpcabi_version");
static_assert(std::is_same<decltype(&mpcabi_version_string), Text>::value, "mpcabi_version_string");
static_assert(std::is_same<decltype(&mpcabi_protocol_version), Number>::value, "mpcabi_protocol_version");
static_assert(std::is_same<decltype(&mpcabi_max_object_name_length), Limit>::value, "mpcabi_max_object_name_length");
static_assert(std::is_same<decltype(&mpcabi_heap_options_init), OptionsInit>::value, "mpcabi_heap_options_init");
static_assert(std::is_same<decltype(&mpcabi_heap_create), Create>::value, "mpcabi_heap_create");
static_assert(std::is_same<decltype(&mpcabi_heap_open), Open>::value, "mpcabi_heap_open");
static_assert(std::is_same<decltype(&mpcabi_heap_close), Close>::value, "mpcabi_heap_close");
static_assert(std::is_same<decltype(&mpcabi_heap_alloc), Alloc>::value, "mpcabi_heap_alloc");
static_assert(std::is_same<decltype(&mpcabi_heap_alloc_zeroed), AllocZeroed>::value, "mpcabi_heap_alloc_zeroed");
static_assert(std::is_same<decltype(&mpcabi_heap_malloc), Malloc>::value, "mpcabi_heap_malloc");
static_assert(std::is_same<decltype(&mpcabi_heap_calloc), Calloc>::value, "mpcabi_heap_calloc");
static_assert(std::is_same<decltype(&mpcabi_heap_free), Free>::value, "mpcabi_heap_free");
static_assert(std::is_same<decltype(&mpcabi_heap_refresh), Close>::value, "mpcabi_heap_refresh");
static_assert(std::is_same<decltype(&mpcabi_heap_contains), Contains>::value, "mpcabi_heap_contains");
static_assert(std::is_same<decltype(&mpcabi_heap_is_owner), FlagQuery>::value, "mpcabi_heap_is_owner");
static_assert(std::is_same<decltype(&mpcabi_heap_base_address), AddressQuery>::value, "mpcabi_heap_base_address");
static_assert(std::is_same<decltype(&mpcabi_heap_reserved_bytes), SizeQuery>::value, "mpcabi_heap_reserved_bytes");
static_assert(std::is_same<decltype(&mpcabi_heap_segment_bytes), SizeQuery>::value, "mpcabi_heap_segment_bytes");
static_assert(std::is_same<decltype(&mpcabi_heap_segment_count), SizeQuery>::value, "mpcabi_heap_segment_count");
static_assert(std::is_same<decltype(&mpcabi_heap_segment_capacity), SizeQuery>::value, "mpcabi_heap_segment_capacity");
static_assert(std::is_same<decltype(&mpcabi_heap_max_allocation_bytes), SizeQuery>::value,
              "mpcabi_heap_max_allocation_bytes");
static_assert(std::is_same<decltype(&mpcabi_heap_max_name_length), Limit>::value, "mpcabi_heap_max_name_length");
static_assert(std::is_same<decltype(&mpcabi_heap_max_segment_count), Limit>::value, "mpcabi_heap_max_segment_count");
static_assert(std::is_same<decltype(&mpcabi_heap_min_segment_bytes), Limit>::value, "mpcabi_heap_min_segment_bytes");
static_assert(std::is_same<decltype(&mpcabi_heap_max_segment_bytes), Limit>::value, "mpcabi_heap_max_segment_bytes");
static_assert(std::is_same<decltype(&mpcabi_heap_page_size), Limit>::value, "mpcabi_heap_page_size");
static_assert(std::is_same<decltype(&mpcabi_heap_base_alignment), Limit>::value, "mpcabi_heap_base_alignment");
static_assert(std::is_same<decltype(&mpcabi_heap_alignment), Limit>::value, "mpcabi_heap_alignment");
static_assert(std::is_same<decltype(&mpcabi_heap_max_open_heaps), Limit>::value, "mpcabi_heap_max_open_heaps");
static_assert(std::is_same<decltype(&mpcabi_heap_layout_version), Number>::value, "mpcabi_heap_layout_version");

TEST(CAbiContract, TheHeadersWorkFromC99)
{
    EXPECT_EQ(mpcabi_c99_check(), 35);
}

TEST(CAbiContract, StatusStringNamesEveryStatus)
{
    const std::array<std::pair<mpcabi_status, const char*>, 11U> names{{
        {mpcabi_status_ok, "mpcabi_status_ok"},
        {mpcabi_status_invalid_argument, "mpcabi_status_invalid_argument"},
        {mpcabi_status_timeout, "mpcabi_status_timeout"},
        {mpcabi_status_invalid_name, "mpcabi_status_invalid_name"},
        {mpcabi_status_protocol_mismatch, "mpcabi_status_protocol_mismatch"},
        {mpcabi_status_exhausted, "mpcabi_status_exhausted"},
        {mpcabi_status_os_error, "mpcabi_status_os_error"},
        {mpcabi_status_runtime_error, "mpcabi_status_runtime_error"},
        {mpcabi_status_abandoned, "mpcabi_status_abandoned"},
        {mpcabi_status_closed, "mpcabi_status_closed"},
        {mpcabi_status_remote_error, "mpcabi_status_remote_error"},
    }};
    for (const std::pair<mpcabi_status, const char*>& name : names)
    {
        EXPECT_TRUE(std::strcmp(mpcabi_status_string(name.first), name.second) == 0);
    }
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): a status without a name is under test
    EXPECT_TRUE(std::strcmp(mpcabi_status_string(static_cast<mpcabi_status>(11)), "mpcabi_status_unknown") == 0);
    EXPECT_TRUE(std::strcmp(mpcabi_status_string(mpcabi_status_force_32bit), "mpcabi_status_unknown") == 0);
}

TEST(CAbiContract, LastErrorReportsEveryCode)
{
    using Code = mpcabi::LastErrorCode;
    const std::array<std::pair<Code, mpcabi_status>, 11U> codes{{
        {Code::None, mpcabi_status_ok},
        {Code::InvalidArgument, mpcabi_status_invalid_argument},
        {Code::Timeout, mpcabi_status_timeout},
        {Code::InvalidName, mpcabi_status_invalid_name},
        {Code::ProtocolMismatch, mpcabi_status_protocol_mismatch},
        {Code::Exhausted, mpcabi_status_exhausted},
        {Code::OsError, mpcabi_status_os_error},
        {Code::RuntimeError, mpcabi_status_runtime_error},
        {Code::Abandoned, mpcabi_status_abandoned},
        {Code::Closed, mpcabi_status_closed},
        {Code::Remote, mpcabi_status_remote_error},
    }};
    for (const std::pair<Code, mpcabi_status>& code : codes)
    {
        mpcabi::detail::setLastError(code.first, "contract");
        EXPECT_EQ(mpcabi_last_error_code(), code.second);
        EXPECT_TRUE(std::strcmp(mpcabi_last_error_message(), "contract") == 0);
    }
    mpcabi_last_error_clear();
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_ok);
    EXPECT_TRUE(std::strcmp(mpcabi_last_error_message(), "") == 0);
}

TEST(CAbiContract, VersionMatchesTheHeaders)
{
    // The check of a program that loads mpcabi at run time.
    EXPECT_EQ(mpcabi_version(), MPCABI_VERSION_NUMBER);
    EXPECT_TRUE(std::strcmp(mpcabi_version_string(), MPCABI_VERSION_STRING) == 0);
    EXPECT_EQ(MPCABI_VERSION_NUMBER, (static_cast<std::uint32_t>(MPCABI_VERSION_MAJOR) << 16U) |
                                         (static_cast<std::uint32_t>(MPCABI_VERSION_MINOR) << 8U) |
                                         static_cast<std::uint32_t>(MPCABI_VERSION_PATCH));
    const std::string dotted = std::to_string(MPCABI_VERSION_MAJOR) + "." + std::to_string(MPCABI_VERSION_MINOR) + "." +
                               std::to_string(MPCABI_VERSION_PATCH);
    EXPECT_TRUE(dotted == MPCABI_VERSION_STRING);
    EXPECT_EQ(mpcabi_protocol_version(), mpcabi::ProtocolVersion);
}

TEST(CAbiContract, LimitsMatchTheCppConstants)
{
    EXPECT_EQ(mpcabi_max_object_name_length(), mpcabi::os::MaxObjectNameBytes - 1U);
    EXPECT_EQ(mpcabi_heap_max_name_length(), mpcabi::heap::MaxHeapNameLength);
    EXPECT_EQ(mpcabi_heap_max_segment_count(), mpcabi::heap::MaxHeapSegmentCount);
    EXPECT_EQ(mpcabi_heap_min_segment_bytes(), mpcabi::heap::MinimumSegmentBytes);
    const std::size_t pageBytes = mpcabi_heap_page_size();
    EXPECT_TRUE((pageBytes >= 4096U) && ((pageBytes & (pageBytes - 1U)) == 0U));
    const std::size_t largestSegment = mpcabi_heap_max_segment_bytes();
    EXPECT_EQ(largestSegment % pageBytes, 0U);
    EXPECT_TRUE(largestSegment <= std::numeric_limits<std::uint32_t>::max());
    EXPECT_TRUE((largestSegment + pageBytes) > std::numeric_limits<std::uint32_t>::max());
#if defined(_WIN32)
    EXPECT_EQ(mpcabi_heap_base_alignment(), 65536U);
#else
    EXPECT_EQ(mpcabi_heap_base_alignment(), pageBytes);
#endif
    EXPECT_EQ(mpcabi_heap_alignment(), mpcabi::heap::DefaultAlignment);
    EXPECT_EQ(mpcabi_heap_max_open_heaps(), mpcabi::heap::MaxFaultMappedHeaps);
    EXPECT_EQ(mpcabi_heap_layout_version(), mpcabi::heap::HeapLayoutVersion);
}

TEST(CAbiValidation, NullHandlesAndOutputPointersAreInvalidArguments)
{
    const auto invalid = [](const mpcabi_status status) { return status == mpcabi_status_invalid_argument; };
    mpcabi_heap_options options;
    EXPECT_TRUE(invalid(mpcabi_heap_options_init(nullptr, sizeof options)));
    EXPECT_EQ(mpcabi_heap_options_init(&options, sizeof options), mpcabi_status_ok);

    mpcabi_last_error_clear();
    mpcabi_heap_handle* heap = notNull<mpcabi_heap_handle>();
    EXPECT_TRUE(invalid(mpcabi_heap_create(nullptr, 32768U, 8192U, 4U, &options, &heap)));
    EXPECT_TRUE(heap == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_invalid_argument);
    EXPECT_TRUE(std::strlen(mpcabi_last_error_message()) > 0U);
    EXPECT_TRUE(invalid(mpcabi_heap_create(uniqueName("no_out").c_str(), 32768U, 8192U, 4U, &options, nullptr)));
    heap = notNull<mpcabi_heap_handle>();
    EXPECT_TRUE(invalid(mpcabi_heap_open(nullptr, &options, &heap)));
    EXPECT_TRUE(heap == nullptr);
    EXPECT_TRUE(invalid(mpcabi_heap_open(uniqueName("no_out").c_str(), &options, nullptr)));
    EXPECT_TRUE(invalid(mpcabi_heap_close(nullptr)));

    void* pointer = notNull<void>();
    EXPECT_TRUE(invalid(mpcabi_heap_alloc(nullptr, 64U, &pointer)));
    EXPECT_TRUE(pointer == nullptr);
    EXPECT_TRUE(invalid(mpcabi_heap_alloc(nullptr, 64U, nullptr)));
    pointer = notNull<void>();
    EXPECT_TRUE(invalid(mpcabi_heap_alloc_zeroed(nullptr, 1U, 64U, &pointer)));
    EXPECT_TRUE(pointer == nullptr);
    EXPECT_TRUE(invalid(mpcabi_heap_alloc_zeroed(nullptr, 1U, 64U, nullptr)));
    mpcabi_last_error_clear();
    EXPECT_TRUE(mpcabi_heap_malloc(nullptr, 64U) == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_invalid_argument);
    mpcabi_last_error_clear();
    EXPECT_TRUE(mpcabi_heap_calloc(nullptr, 1U, 64U) == nullptr);
    EXPECT_EQ(mpcabi_last_error_code(), mpcabi_status_invalid_argument);
    EXPECT_TRUE(invalid(mpcabi_heap_free(nullptr, nullptr)));
    EXPECT_TRUE(invalid(mpcabi_heap_refresh(nullptr)));

    const int somewhere = 0;
    int flag = 1;
    EXPECT_TRUE(invalid(mpcabi_heap_contains(nullptr, &somewhere, &flag)));
    EXPECT_EQ(flag, 0);
    EXPECT_TRUE(invalid(mpcabi_heap_contains(nullptr, &somewhere, nullptr)));
    flag = 1;
    EXPECT_TRUE(invalid(mpcabi_heap_is_owner(nullptr, &flag)));
    EXPECT_EQ(flag, 0);
    EXPECT_TRUE(invalid(mpcabi_heap_is_owner(nullptr, nullptr)));
    std::uintptr_t address = 1U;
    EXPECT_TRUE(invalid(mpcabi_heap_base_address(nullptr, &address)));
    EXPECT_EQ(address, 0U);
    EXPECT_TRUE(invalid(mpcabi_heap_base_address(nullptr, nullptr)));
    for (const SizeQuery query : {&mpcabi_heap_reserved_bytes, &mpcabi_heap_segment_bytes, &mpcabi_heap_segment_count,
                                  &mpcabi_heap_segment_capacity, &mpcabi_heap_max_allocation_bytes})
    {
        std::size_t value = 1U;
        EXPECT_TRUE(invalid(query(nullptr, &value)));
        EXPECT_EQ(value, 0U);
        EXPECT_TRUE(invalid(query(nullptr, nullptr)));
    }
}

TEST(CAbiValidation, InvalidNamesAndSizesFailBeforeAnythingIsReserved)
{
    // These checks come before the fault backend and any reservation, so they hold without the backend.
    const std::string name = uniqueName("invalid_sizes");
    const std::string tooLong(mpcabi_heap_max_name_length() + 1U, 'n');
    mpcabi_heap_handle* heap = nullptr;
    for (const char* const badName : {"", "bad/name", "bad name", tooLong.c_str()})
    {
        EXPECT_EQ(mpcabi_heap_create(badName, 32768U, 8192U, 4U, nullptr, &heap), mpcabi_status_invalid_name);
        EXPECT_EQ(mpcabi_heap_open(badName, nullptr, &heap), mpcabi_status_invalid_name);
        EXPECT_TRUE(heap == nullptr);
    }

    struct Sizes final
    {
        std::size_t reservedBytes;
        std::size_t segmentBytes;
        std::size_t maxSegments;
    };
    const std::size_t pageBytes = mpcabi_heap_page_size();
    const std::array<Sizes, 7U> invalidSizes{{{0U, 8192U, 4U},
                                              {32768U + 1U, 8192U, 4U},
                                              {32768U, pageBytes + 1U, 4U},
                                              {32768U, 8192U, 0U},
                                              {32768U, 8192U, 2U},
                                              {8192U, 16384U, 1U},
                                              {32768U, 8192U, mpcabi_heap_max_segment_count() + 1U}}};
    for (const Sizes& sizes : invalidSizes)
    {
        heap = notNull<mpcabi_heap_handle>();
        EXPECT_EQ(mpcabi_heap_create(name.c_str(), sizes.reservedBytes, sizes.segmentBytes, sizes.maxSegments, nullptr,
                                     &heap),
                  mpcabi_status_invalid_argument);
        EXPECT_TRUE(heap == nullptr);
    }

    // A base that is not a multiple of mpcabi_heap_base_alignment(), and the last aligned base, where a window of two
    // alignments passes the end of the address space.
    mpcabi_heap_options options;
    EXPECT_EQ(mpcabi_heap_options_init(&options, sizeof options), mpcabi_status_ok);
    const std::uintptr_t alignment = mpcabi_heap_base_alignment();
    const std::array<std::uintptr_t, 2U> bases{
        {alignment + 1U, std::numeric_limits<std::uintptr_t>::max() - (alignment - 1U)}};
    for (const std::uintptr_t base : bases)
    {
        options.fixed_base_address = base;
        EXPECT_EQ(mpcabi_heap_create(name.c_str(), 2U * alignment, alignment, 2U, &options, &heap),
                  mpcabi_status_invalid_argument);
        EXPECT_TRUE(heap == nullptr);
    }
    EXPECT_TRUE(std::strstr(mpcabi_last_error_message(), "passes the end of the address space") != nullptr);
}

TEST(CAbiValidation, OptionsStructSizeRules)
{
    mpcabi_heap_options options;
    EXPECT_EQ(mpcabi_heap_options_init(&options, sizeof options - 1U), mpcabi_status_invalid_argument);
    EXPECT_EQ(mpcabi_heap_options_init(&options, 4097U), mpcabi_status_invalid_argument);
    EXPECT_EQ(mpcabi_heap_options_init(&options, sizeof options), mpcabi_status_ok);
    EXPECT_EQ(options.struct_size, sizeof options);
    EXPECT_TRUE((options.fixed_base_address == 0U) && (options.windows_security_descriptor == nullptr));
    EXPECT_EQ(options.windows_global_namespace, 0U);
    EXPECT_EQ(options.posix_mode, 0600U);
    EXPECT_EQ(options.open_timeout_ms, 5000U);
    EXPECT_EQ(options.reserved, 0U);

    // A larger structure: init zeroes the bytes this library does not know.
    NewerOptions newer{};
    std::memset(&newer, 0xFF, sizeof newer);
    EXPECT_EQ(mpcabi_heap_options_init(&newer.known, sizeof newer), mpcabi_status_ok);
    EXPECT_EQ(newer.known.struct_size, sizeof newer);
    EXPECT_EQ(newer.known.posix_mode, 0600U);
    bool tailIsZero = true;
    for (const unsigned char byte : newer.added)
    {
        tailIsZero = tailIsZero && (byte == 0U);
    }
    EXPECT_TRUE(tailIsZero);

    // create and open read struct_size bytes. A heap that does not exist fails with os_error once the options pass.
    const std::string missing = uniqueName("missing");
    const auto openMissing = [&missing](const mpcabi_heap_options* const heapOptions)
    {
        mpcabi_heap_handle* heap = notNull<mpcabi_heap_handle>();
        const mpcabi_status status = mpcabi_heap_open(missing.c_str(), heapOptions, &heap);
        return (heap == nullptr) ? status : mpcabi_status_runtime_error;
    };
    EXPECT_EQ(openMissing(nullptr), mpcabi_status_os_error);
    EXPECT_EQ(openMissing(&newer.known), mpcabi_status_os_error);
    newer.added[5U] = 1U;
    EXPECT_EQ(openMissing(&newer.known), mpcabi_status_invalid_argument);
    mpcabi_heap_handle* heap = nullptr;
    EXPECT_EQ(mpcabi_heap_create(missing.c_str(), 32768U, 8192U, 4U, &newer.known, &heap),
              mpcabi_status_invalid_argument);
    newer.added[5U] = 0U;
    newer.known.struct_size = sizeof(mpcabi_heap_options) - 1U;
    EXPECT_EQ(openMissing(&newer.known), mpcabi_status_invalid_argument);
    EXPECT_TRUE(std::strstr(mpcabi_last_error_message(), "struct_size") != nullptr);
    newer.known.struct_size = 4097U;
    EXPECT_EQ(openMissing(&newer.known), mpcabi_status_invalid_argument);

    // Fields out of range.
    EXPECT_EQ(mpcabi_heap_options_init(&options, sizeof options), mpcabi_status_ok);
    options.reserved = 1U;
    EXPECT_EQ(openMissing(&options), mpcabi_status_invalid_argument);
    options.reserved = 0U;
    options.posix_mode = 010000U;
    EXPECT_EQ(openMissing(&options), mpcabi_status_invalid_argument);
    options.posix_mode = 0600U;
    options.windows_global_namespace = 2U;
    EXPECT_EQ(openMissing(&options), mpcabi_status_invalid_argument);
    options.windows_global_namespace = 0U;
    EXPECT_EQ(openMissing(&options), mpcabi_status_os_error);
}
