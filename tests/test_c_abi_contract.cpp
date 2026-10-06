#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <mpcabi/c_api/error.h>
#include <mpcabi/heap/c_api.h>
#include <type_traits>

namespace
{
    using HeapCreateSignature = mpcabi_heap_status (*)(const char*, std::size_t, std::size_t, std::size_t,
                                                       mpcabi_heap_handle**) noexcept;
    using HeapCreateAtSignature = mpcabi_heap_status (*)(const char*, std::size_t, std::size_t, std::size_t,
                                                         std::uintptr_t, mpcabi_heap_handle**) noexcept;
    using HeapOpenSignature = mpcabi_heap_status (*)(const char*, mpcabi_heap_handle**) noexcept;
    using HeapOpenAtSignature = mpcabi_heap_status (*)(const char*, std::uintptr_t, mpcabi_heap_handle**) noexcept;
    using HeapDestroySignature = void (*)(mpcabi_heap_handle*) noexcept;
    using HeapMallocSignature = void* (*)(mpcabi_heap_handle*, std::size_t) noexcept;
    using HeapCallocSignature = void* (*)(mpcabi_heap_handle*, std::size_t, std::size_t) noexcept;
    using HeapFreeSignature = void (*)(mpcabi_heap_handle*, void*) noexcept;
    using HeapSupportsRawPointersSignature = int (*)(mpcabi_heap_handle*) noexcept;
    using HeapAddressSignature = std::uintptr_t (*)(mpcabi_heap_handle*) noexcept;
    using HeapSizeSignature = std::size_t (*)(mpcabi_heap_handle*) noexcept;
    using HeapContainsSignature = int (*)(mpcabi_heap_handle*, const void*) noexcept;
    using LastErrorCodeSignature = mpcabi_error_code (*)(void) noexcept;
    using LastErrorMessageSignature = const char* (*)(void) noexcept;
    using ClearLastErrorSignature = void (*)(void) noexcept;
} // namespace

static_assert(mpcabi_error_none == 0, "mpcabi_error_none ABI value changed");
static_assert(mpcabi_error_invalid_argument == 1, "mpcabi_error_invalid_argument ABI value changed");
static_assert(mpcabi_error_timeout == 2, "mpcabi_error_timeout ABI value changed");
static_assert(mpcabi_error_invalid_name == 3, "mpcabi_error_invalid_name ABI value changed");
static_assert(mpcabi_error_protocol_mismatch == 4, "mpcabi_error_protocol_mismatch ABI value changed");
static_assert(mpcabi_error_exhausted == 5, "mpcabi_error_exhausted ABI value changed");
static_assert(mpcabi_error_os_error == 6, "mpcabi_error_os_error ABI value changed");
static_assert(mpcabi_error_runtime_error == 7, "mpcabi_error_runtime_error ABI value changed");

static_assert(mpcabi_heap_status_ok == 0, "mpcabi_heap_status_ok ABI value changed");
static_assert(mpcabi_heap_status_invalid_argument == 1, "mpcabi_heap_status_invalid_argument ABI value changed");
static_assert(mpcabi_heap_status_exhausted == 2, "mpcabi_heap_status_exhausted ABI value changed");
static_assert(mpcabi_heap_status_os_error == 3, "mpcabi_heap_status_os_error ABI value changed");
static_assert(mpcabi_heap_status_error == 4, "mpcabi_heap_status_error ABI value changed");

static_assert(std::is_same<decltype(&mpcabi_heap_create), HeapCreateSignature>::value,
              "mpcabi_heap_create ABI signature changed");
static_assert(std::is_same<decltype(&mpcabi_heap_create_at), HeapCreateAtSignature>::value,
              "mpcabi_heap_create_at ABI signature changed");
static_assert(std::is_same<decltype(&mpcabi_heap_open_existing_server_heap), HeapOpenSignature>::value,
              "mpcabi_heap_open_existing_server_heap ABI signature changed");
static_assert(std::is_same<decltype(&mpcabi_heap_open_existing_server_heap_at), HeapOpenAtSignature>::value,
              "mpcabi_heap_open_existing_server_heap_at ABI signature changed");
static_assert(std::is_same<decltype(&mpcabi_heap_destroy), HeapDestroySignature>::value,
              "mpcabi_heap_destroy ABI signature changed");
static_assert(std::is_same<decltype(&mpcabi_heap_malloc), HeapMallocSignature>::value,
              "mpcabi_heap_malloc ABI signature changed");
static_assert(std::is_same<decltype(&mpcabi_heap_calloc), HeapCallocSignature>::value,
              "mpcabi_heap_calloc ABI signature changed");
static_assert(std::is_same<decltype(&mpcabi_heap_free), HeapFreeSignature>::value,
              "mpcabi_heap_free ABI signature changed");
static_assert(std::is_same<decltype(&mpcabi_heap_supports_raw_pointers), HeapSupportsRawPointersSignature>::value,
              "mpcabi_heap_supports_raw_pointers ABI signature changed");
static_assert(std::is_same<decltype(&mpcabi_heap_fixed_base_address), HeapAddressSignature>::value,
              "mpcabi_heap_fixed_base_address ABI signature changed");
static_assert(std::is_same<decltype(&mpcabi_heap_reserved_bytes), HeapSizeSignature>::value,
              "mpcabi_heap_reserved_bytes ABI signature changed");
static_assert(std::is_same<decltype(&mpcabi_heap_contains), HeapContainsSignature>::value,
              "mpcabi_heap_contains ABI signature changed");
static_assert(std::is_same<decltype(&mpcabi_last_error_code), LastErrorCodeSignature>::value,
              "mpcabi_last_error_code ABI signature changed");
static_assert(std::is_same<decltype(&mpcabi_last_error_message), LastErrorMessageSignature>::value,
              "mpcabi_last_error_message ABI signature changed");
static_assert(std::is_same<decltype(&mpcabi_clear_last_error), ClearLastErrorSignature>::value,
              "mpcabi_clear_last_error ABI signature changed");
static_assert(std::is_pointer<mpcabi_heap_handle*>::value, "mpcabi_heap_handle must remain an opaque handle type");

TEST(CAbiContract, StableValuesAreVisibleAtRuntime)
{
    EXPECT_EQ(mpcabi_error_none, 0);
    EXPECT_EQ(mpcabi_heap_status_ok, 0);
}
