// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "host_memory.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mpcabi/c_api/heap.h>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/detail/static_string.hpp>
#include <mpcabi/heap/error.hpp>
#include <mpcabi/heap/limits.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/os/name.hpp>
#include <new>

/// The heap behind a C handle; it owns its window.
struct mpcabi_heap_handle
{
    mpcabi::heap::SharedHeap heap;
};

namespace mpcabi::heap::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// The C API's way to the private factories and tryFree of SharedHeap.
    struct HeapCApi final
    {
        static SharedHeap create(const char* const name, const std::size_t reservedBytes,
                                 const std::size_t segmentBytes, const std::size_t maxSegments,
                                 const HeapOptions& options)
        {
            return SharedHeap::create(name, reservedBytes, segmentBytes, maxSegments, options);
        }

        static SharedHeap open(const char* const name, const HeapOptions& options)
        {
            return SharedHeap::open(name, options);
        }

        static bool free(SharedHeap& heap, void* const pointer) noexcept
        {
            return heap.tryFree(pointer);
        }
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap::detail

namespace
{
    using mpcabi::LastErrorCode;
    using mpcabi::heap::HeapOptions;
    using mpcabi::heap::SharedHeap;
    using mpcabi::heap::detail::HeapCApi;

    /// struct_size of mpcabi_heap_options in mpcabi 0.1.0, the smallest the library accepts.
    constexpr std::size_t MinimumOptionsBytes = offsetof(mpcabi_heap_options, reserved) + sizeof(std::uint32_t);
    constexpr std::size_t MaximumOptionsBytes = 4096U;
    static_assert(sizeof(mpcabi_heap_options) == MinimumOptionsBytes,
                  "readOptions reads every field directly; a larger structure needs defaults for older callers");

    /// Records a failure as the last error and returns its status, which has the same value (status.cpp).
    mpcabi_status fail(const LastErrorCode code, const char* const message) noexcept
    {
        mpcabi::detail::setLastError(code, message);
        return static_cast<mpcabi_status>(code);
    }

    /// The status of the failure that the heap just recorded as the last error.
    mpcabi_status recordedFailure() noexcept
    {
        return static_cast<mpcabi_status>(mpcabi::detail::lastErrorCode());
    }

    mpcabi_status nullHeap() noexcept
    {
        return fail(LastErrorCode::InvalidArgument, "heap handle is NULL");
    }

    /// InvalidArgument "<what> <value> is not in <MinimumOptionsBytes> to <MaximumOptionsBytes>".
    mpcabi_status optionsSizeOutOfRange(const char* const what, const std::size_t value) noexcept
    {
        mpcabi::detail::StaticString<128U> message{what};
        message.append(" ");
        message.appendUnsigned(value);
        message.append(" is not in ");
        message.appendUnsigned(MinimumOptionsBytes);
        message.append(" to ");
        message.appendUnsigned(MaximumOptionsBytes);
        return fail(LastErrorCode::InvalidArgument, message.c_str());
    }

    /// Turns the caller's options, NULL for the defaults, into HeapOptions. Reads struct_size bytes, and those past
    /// the structure this library knows must be zero.
    mpcabi_status readOptions(const mpcabi_heap_options* const options, HeapOptions& heapOptions) noexcept
    {
        if (options == nullptr)
        {
            return mpcabi_status_ok;
        }
        const std::size_t size = options->struct_size;
        if ((size < MinimumOptionsBytes) || (size > MaximumOptionsBytes))
        {
            return optionsSizeOutOfRange("mpcabi_heap_options.struct_size", size);
        }
        const auto* const bytes = reinterpret_cast<const unsigned char*>(options);
        for (std::size_t index = sizeof(mpcabi_heap_options); index < size; ++index)
        {
            if (bytes[index] != 0U)
            {
                return fail(LastErrorCode::InvalidArgument,
                            "mpcabi_heap_options: a byte past the options this library knows is not 0");
            }
        }
        if (options->reserved != 0U)
        {
            return fail(LastErrorCode::InvalidArgument, "mpcabi_heap_options.reserved is not 0");
        }
        if (options->windows_global_namespace > 1U)
        {
            return fail(LastErrorCode::InvalidArgument, "mpcabi_heap_options.windows_global_namespace is not 0 or 1");
        }
        if (options->posix_mode > 07777U)
        {
            return fail(LastErrorCode::InvalidArgument, "mpcabi_heap_options.posix_mode is above 07777");
        }
        heapOptions.fixedBaseAddress = mpcabi::detail::pointerFromAddress<void>(options->fixed_base_address);
        heapOptions.access.windowsSecurityDescriptor = options->windows_security_descriptor;
        heapOptions.access.objectNamespace = (options->windows_global_namespace == 1U)
                                                 ? mpcabi::os::ObjectNamespace::Global
                                                 : mpcabi::os::ObjectNamespace::Local;
        heapOptions.access.posixMode = options->posix_mode;
        heapOptions.openTimeout = std::chrono::milliseconds{options->open_timeout_ms};
        return mpcabi_status_ok;
    }

    /// Stores a new handle on the heap that `makeHeap` returns in `*outHeap`. The factories throw HeapError only; the
    /// catch-all keeps anything else from crossing the C boundary.
    template <typename TMakeHeap>
    mpcabi_status storeNewHandle(mpcabi_heap_handle** const outHeap, const TMakeHeap& makeHeap) noexcept
    {
        std::unique_ptr<mpcabi_heap_handle> handle{new (std::nothrow) mpcabi_heap_handle{}};
        if (handle == nullptr)
        {
            return fail(LastErrorCode::Exhausted, "out of memory for a heap handle");
        }
        try
        {
            handle->heap = makeHeap();
        }
        catch (const mpcabi::heap::HeapError& error)
        {
            return fail(error.code(), error.what());
        }
        catch (...)
        {
            return fail(LastErrorCode::RuntimeError, "shared heap: unknown failure");
        }
        *outHeap = handle.release();
        return mpcabi_status_ok;
    }

    /// Stores what `read` returns for the heap in `*out`; 0 and InvalidArgument for a NULL heap.
    template <typename TValue, typename TRead>
    mpcabi_status query(const mpcabi_heap_handle* const heap, TValue* const out, const TRead& read) noexcept
    {
        if (out == nullptr)
        {
            return fail(LastErrorCode::InvalidArgument, "heap query output pointer is NULL");
        }
        *out = TValue{};
        if (heap == nullptr)
        {
            return nullHeap();
        }
        *out = read(heap->heap);
        return mpcabi_status_ok;
    }
} // namespace

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_options_init(mpcabi_heap_options* const options,
                                                                         const size_t options_size) noexcept
{
    if (options == nullptr)
    {
        return fail(LastErrorCode::InvalidArgument, "mpcabi_heap_options_init: options is NULL");
    }
    if ((options_size < MinimumOptionsBytes) || (options_size > MaximumOptionsBytes))
    {
        return optionsSizeOutOfRange("mpcabi_heap_options_init: options_size", options_size);
    }
    std::memset(options, 0, options_size);
    options->struct_size = options_size;
    options->posix_mode = mpcabi::os::ObjectAccess{}.posixMode;
    options->open_timeout_ms = mpcabi::heap::DefaultHeapOpenTimeoutMs;
    return mpcabi_status_ok;
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_create(const char* const name, const size_t reserved_bytes,
                                                                   const size_t segment_bytes,
                                                                   const size_t max_segments,
                                                                   const mpcabi_heap_options* const options,
                                                                   mpcabi_heap_handle** const out_heap) noexcept
{
    if (out_heap == nullptr)
    {
        return fail(LastErrorCode::InvalidArgument, "mpcabi_heap_create: out_heap is NULL");
    }
    *out_heap = nullptr;
    HeapOptions heapOptions{};
    const mpcabi_status status = readOptions(options, heapOptions);
    if (status != mpcabi_status_ok)
    {
        return status;
    }
    return storeNewHandle(out_heap, [&]()
                          { return HeapCApi::create(name, reserved_bytes, segment_bytes, max_segments, heapOptions); });
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_open(const char* const name,
                                                                 const mpcabi_heap_options* const options,
                                                                 mpcabi_heap_handle** const out_heap) noexcept
{
    if (out_heap == nullptr)
    {
        return fail(LastErrorCode::InvalidArgument, "mpcabi_heap_open: out_heap is NULL");
    }
    *out_heap = nullptr;
    HeapOptions heapOptions{};
    const mpcabi_status status = readOptions(options, heapOptions);
    if (status != mpcabi_status_ok)
    {
        return status;
    }
    return storeNewHandle(out_heap, [&]() { return HeapCApi::open(name, heapOptions); });
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_close(mpcabi_heap_handle* const heap) noexcept
{
    if (heap == nullptr)
    {
        return nullHeap();
    }
    delete heap;
    return mpcabi_status_ok;
}

extern "C" MPCABI_API void* MPCABI_CALL mpcabi_heap_malloc(mpcabi_heap_handle* const heap, const size_t bytes) noexcept
{
    if (heap == nullptr)
    {
        static_cast<void>(nullHeap());
        return nullptr;
    }
    return heap->heap.malloc(bytes);
}

extern "C" MPCABI_API void* MPCABI_CALL mpcabi_heap_calloc(mpcabi_heap_handle* const heap, const size_t count,
                                                           const size_t bytes) noexcept
{
    if (heap == nullptr)
    {
        static_cast<void>(nullHeap());
        return nullptr;
    }
    return heap->heap.calloc(count, bytes);
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_alloc(mpcabi_heap_handle* const heap, const size_t bytes,
                                                                  void** const out_pointer) noexcept
{
    if (out_pointer == nullptr)
    {
        return fail(LastErrorCode::InvalidArgument, "mpcabi_heap_alloc: out_pointer is NULL");
    }
    *out_pointer = mpcabi_heap_malloc(heap, bytes);
    return (*out_pointer != nullptr) ? mpcabi_status_ok : recordedFailure();
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_alloc_zeroed(mpcabi_heap_handle* const heap,
                                                                         const size_t count, const size_t bytes,
                                                                         void** const out_pointer) noexcept
{
    if (out_pointer == nullptr)
    {
        return fail(LastErrorCode::InvalidArgument, "mpcabi_heap_alloc_zeroed: out_pointer is NULL");
    }
    *out_pointer = mpcabi_heap_calloc(heap, count, bytes);
    return (*out_pointer != nullptr) ? mpcabi_status_ok : recordedFailure();
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_free(mpcabi_heap_handle* const heap,
                                                                 void* const pointer) noexcept
{
    if (heap == nullptr)
    {
        return nullHeap();
    }
    return HeapCApi::free(heap->heap, pointer) ? mpcabi_status_ok : recordedFailure();
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_refresh(mpcabi_heap_handle* const heap) noexcept
{
    if (heap == nullptr)
    {
        return nullHeap();
    }
    return heap->heap.refresh() ? mpcabi_status_ok : recordedFailure();
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_contains(const mpcabi_heap_handle* const heap,
                                                                     const void* const pointer,
                                                                     int* const out_contains) noexcept
{
    return query(heap, out_contains, [pointer](const SharedHeap& shared) { return shared.contains(pointer) ? 1 : 0; });
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_is_owner(const mpcabi_heap_handle* const heap,
                                                                     int* const out_is_owner) noexcept
{
    return query(heap, out_is_owner, [](const SharedHeap& shared) { return shared.ownsStorage() ? 1 : 0; });
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_base_address(const mpcabi_heap_handle* const heap,
                                                                         uintptr_t* const out_address) noexcept
{
    return query(heap, out_address, [](const SharedHeap& shared)
                 { return mpcabi::detail::addressFromPointer(shared.fixedBaseAddress()); });
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_reserved_bytes(const mpcabi_heap_handle* const heap,
                                                                           size_t* const out_bytes) noexcept
{
    return query(heap, out_bytes, [](const SharedHeap& shared) { return shared.reservedBytes(); });
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_segment_bytes(const mpcabi_heap_handle* const heap,
                                                                          size_t* const out_bytes) noexcept
{
    return query(heap, out_bytes, [](const SharedHeap& shared) { return shared.segmentBytes(); });
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_segment_count(const mpcabi_heap_handle* const heap,
                                                                          size_t* const out_count) noexcept
{
    return query(heap, out_count, [](const SharedHeap& shared) { return shared.segmentCount(); });
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_segment_capacity(const mpcabi_heap_handle* const heap,
                                                                             size_t* const out_count) noexcept
{
    return query(heap, out_count, [](const SharedHeap& shared) { return shared.segmentCapacity(); });
}

extern "C" MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_max_allocation_bytes(const mpcabi_heap_handle* const heap,
                                                                                 size_t* const out_bytes) noexcept
{
    return query(heap, out_bytes, [](const SharedHeap& shared) { return shared.maxAllocationBytes(); });
}

extern "C" MPCABI_API size_t MPCABI_CALL mpcabi_heap_max_name_length(void) noexcept
{
    return mpcabi::heap::MaxHeapNameLength;
}

extern "C" MPCABI_API size_t MPCABI_CALL mpcabi_heap_max_segment_count(void) noexcept
{
    return mpcabi::heap::MaxHeapSegmentCount;
}

extern "C" MPCABI_API size_t MPCABI_CALL mpcabi_heap_min_segment_bytes(void) noexcept
{
    return mpcabi::heap::MinimumSegmentBytes;
}

extern "C" MPCABI_API size_t MPCABI_CALL mpcabi_heap_max_segment_bytes(void) noexcept
{
    // Segment sizes are page multiples that the allocator's 32-bit sizes hold.
    const std::size_t pageBytes = mpcabi::heap::detail::hostPageBytes();
    return (static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()) / pageBytes) * pageBytes;
}

extern "C" MPCABI_API size_t MPCABI_CALL mpcabi_heap_page_size(void) noexcept
{
    return mpcabi::heap::detail::hostPageBytes();
}

extern "C" MPCABI_API size_t MPCABI_CALL mpcabi_heap_base_alignment(void) noexcept
{
    return mpcabi::heap::detail::hostBaseAlignment();
}

extern "C" MPCABI_API size_t MPCABI_CALL mpcabi_heap_alignment(void) noexcept
{
    return mpcabi::heap::DefaultAlignment;
}

extern "C" MPCABI_API size_t MPCABI_CALL mpcabi_heap_max_open_heaps(void) noexcept
{
    return mpcabi::heap::MaxFaultMappedHeaps;
}

extern "C" MPCABI_API uint32_t MPCABI_CALL mpcabi_heap_layout_version(void) noexcept
{
    return mpcabi::heap::HeapLayoutVersion;
}
