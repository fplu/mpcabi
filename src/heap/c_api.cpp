// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements c_api.cpp.

#include <cstring>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/heap/c_api.h>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/virtual_memory.hpp>
#include <new>
#include <utility>

/// Stores a C ABI handle around a C++ fixed-address shared heap object.
struct mpcabi_heap_handle
{
    /// Reserved virtual address window used by raw-pointer mode.
    mpcabi::os::VirtualAddressWindow window;

    /// Mapped C++ heap handle.
    mpcabi::heap::SharedHeap heap;
};

namespace
{
    /// \brief Converts a stable heap error category to a C ABI status and thread-local last error.
    mpcabi_heap_status statusFromHeapError(const mpcabi::heap::HeapError& exception) noexcept
    {
        switch (exception.code())
        {
        case mpcabi::heap::HeapErrorCode::InvalidArgument:
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::InvalidArgument, exception.what());
            return mpcabi_heap_status_invalid_argument;
        case mpcabi::heap::HeapErrorCode::Exhausted:
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::Exhausted, exception.what());
            return mpcabi_heap_status_exhausted;
        case mpcabi::heap::HeapErrorCode::OsError:
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::OsError, exception.what());
            return mpcabi_heap_status_os_error;
        case mpcabi::heap::HeapErrorCode::ProtocolMismatch:
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::ProtocolMismatch, exception.what());
            return mpcabi_heap_status_error;
        case mpcabi::heap::HeapErrorCode::RuntimeError:
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::RuntimeError, exception.what());
            return mpcabi_heap_status_error;
        }
        mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::RuntimeError, exception.what());
        return mpcabi_heap_status_error;
    }

    /// \brief Converts OS exceptions to a C ABI status and thread-local last error.
    mpcabi_heap_status statusFromOsError(const mpcabi::os::Error& exception) noexcept
    {
        mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::OsError, exception.what());
        return mpcabi_heap_status_os_error;
    }

    /// \brief Converts unknown standard exceptions to a C ABI status and thread-local last error.
    mpcabi_heap_status statusFromException(const std::exception& exception) noexcept
    {
        mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::RuntimeError, exception.what());
        return mpcabi_heap_status_error;
    }

    /// \brief Implements invalidArgument.
    mpcabi_heap_status invalidArgument(const char* const message) noexcept
    {
        mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::InvalidArgument, message);
        return mpcabi_heap_status_invalid_argument;
    }

    /// \brief Implements storeHandle.
    mpcabi_heap_status storeHandle(mpcabi_heap_handle* const handle, mpcabi_heap_handle** const outHandle) noexcept
    {
        *outHandle = handle;
        mpcabi::detail::clearLastError();
        return mpcabi_heap_status_ok;
    }

    /// \brief Runs a status-returning C ABI body and translates C++ exceptions.
    template <typename TBody>
    mpcabi_heap_status runHeapStatusApi(TBody&& body) noexcept
    {
        try
        {
            return body();
        }
        catch (const mpcabi::heap::HeapError& exception)
        {
            return statusFromHeapError(exception);
        }
        catch (const mpcabi::os::Error& exception)
        {
            return statusFromOsError(exception);
        }
        catch (const std::exception& exception)
        {
            return statusFromException(exception);
        }
        catch (...)
        {
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::RuntimeError, "unknown C ABI heap failure");
            return mpcabi_heap_status_error;
        }
    }

    /// \brief Runs a pointer-returning C ABI body and translates C++ exceptions.
    template <typename TBody>
    void* runHeapPointerApi(mpcabi_heap_handle* const handle, TBody&& body) noexcept
    {
        if (handle == nullptr)
        {
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::InvalidArgument, "invalid heap handle");
            return nullptr;
        }
        try
        {
            void* const pointer = body(*handle);
            mpcabi::detail::clearLastError();
            return pointer;
        }
        catch (const mpcabi::heap::HeapError& exception)
        {
            static_cast<void>(statusFromHeapError(exception));
            return nullptr;
        }
        catch (const mpcabi::os::Error& exception)
        {
            static_cast<void>(statusFromOsError(exception));
            return nullptr;
        }
        catch (const std::exception& exception)
        {
            static_cast<void>(statusFromException(exception));
            return nullptr;
        }
        catch (...)
        {
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::RuntimeError, "unknown C ABI heap failure");
            return nullptr;
        }
    }

    /// \brief Stores a heap/window pair into a newly allocated C ABI handle.
    mpcabi_heap_status storeNewHandle(mpcabi::os::VirtualAddressWindow window, mpcabi::heap::SharedHeap heap,
                                      mpcabi_heap_handle** const outHandle)
    {
        auto* const handle = new mpcabi_heap_handle{std::move(window), std::move(heap)};
        return storeHandle(handle, outHandle);
    }
} // namespace

/// \brief Implements mpcabi_heap_create.
extern "C" mpcabi_heap_status mpcabi_heap_create(const char* const name, const size_t reservedBytes,
                                                 const size_t segmentBytes, const size_t maxSegments,
                                                 mpcabi_heap_handle** const outHandle) noexcept
{
    if (outHandle != nullptr)
    {
        *outHandle = nullptr;
    }
    if ((name == nullptr) || (outHandle == nullptr))
    {
        return invalidArgument("invalid heap create argument");
    }
    return runHeapStatusApi([&]() noexcept(false) {
        mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserve(reservedBytes);
        mpcabi::heap::SharedHeap heap =
            mpcabi::heap::SharedHeap::createNewAt(name, reservedBytes, segmentBytes, maxSegments, window.base());
        return storeNewHandle(std::move(window), std::move(heap), outHandle);
    });
}

/// \brief Implements mpcabi_heap_create_at.
extern "C" mpcabi_heap_status mpcabi_heap_create_at(const char* const name, const size_t reservedBytes,
                                                    const size_t segmentBytes, const size_t maxSegments,
                                                    const uintptr_t fixedBaseAddress,
                                                    mpcabi_heap_handle** const outHandle) noexcept
{
    if (outHandle != nullptr)
    {
        *outHandle = nullptr;
    }
    if ((name == nullptr) || (outHandle == nullptr) || (fixedBaseAddress == 0U))
    {
        return invalidArgument("invalid heap create_at argument");
    }
    return runHeapStatusApi([&]() noexcept(false) {
        void* const base = mpcabi::detail::pointerFromAddress<void>(fixedBaseAddress);
        mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserveAt(base, reservedBytes);
        mpcabi::heap::SharedHeap heap =
            mpcabi::heap::SharedHeap::createNewAt(name, reservedBytes, segmentBytes, maxSegments, window.base());
        return storeNewHandle(std::move(window), std::move(heap), outHandle);
    });
}

/// \brief Implements mpcabi_heap_open_existing_server_heap.
extern "C" mpcabi_heap_status mpcabi_heap_open_existing_server_heap(const char* const name,
                                                                    mpcabi_heap_handle** const outHandle) noexcept
{
    if (outHandle != nullptr)
    {
        *outHandle = nullptr;
    }
    if ((name == nullptr) || (outHandle == nullptr))
    {
        return invalidArgument("invalid heap open argument");
    }
    return runHeapStatusApi([&]() noexcept(false) {
        const mpcabi::heap::SharedHeapFixedLayout layout =
            mpcabi::heap::SharedHeap::fixedLayoutOfExistingServerHeap(name);
        mpcabi::os::VirtualAddressWindow window =
            mpcabi::os::VirtualAddressWindow::reserveAt(layout.baseAddress, layout.reservedBytes);
        mpcabi::heap::SharedHeap heap = mpcabi::heap::SharedHeap::openExistingServerHeapAt(name, window.base());
        return storeNewHandle(std::move(window), std::move(heap), outHandle);
    });
}

/// \brief Implements mpcabi_heap_open_existing_server_heap_at.
extern "C" mpcabi_heap_status mpcabi_heap_open_existing_server_heap_at(const char* const name,
                                                                       const uintptr_t fixedBaseAddress,
                                                                       mpcabi_heap_handle** const outHandle) noexcept
{
    if (outHandle != nullptr)
    {
        *outHandle = nullptr;
    }
    if ((name == nullptr) || (outHandle == nullptr) || (fixedBaseAddress == 0U))
    {
        return invalidArgument("invalid heap open_at argument");
    }
    return runHeapStatusApi([&]() noexcept(false) {
        const mpcabi::heap::SharedHeapFixedLayout layout =
            mpcabi::heap::SharedHeap::fixedLayoutOfExistingServerHeap(name);
        void* const base = mpcabi::detail::pointerFromAddress<void>(fixedBaseAddress);
        if (base != layout.baseAddress)
        {
            return invalidArgument("fixed heap base mismatch");
        }
        mpcabi::os::VirtualAddressWindow window =
            mpcabi::os::VirtualAddressWindow::reserveAt(base, layout.reservedBytes);
        mpcabi::heap::SharedHeap heap = mpcabi::heap::SharedHeap::openExistingServerHeapAt(name, window.base());
        return storeNewHandle(std::move(window), std::move(heap), outHandle);
    });
}

/// \brief Implements mpcabi_heap_destroy.
extern "C" void mpcabi_heap_destroy(mpcabi_heap_handle* const handle) noexcept
{
    delete handle;
    mpcabi::detail::clearLastError();
}

/// \brief Implements mpcabi_heap_malloc.
extern "C" void* mpcabi_heap_malloc(mpcabi_heap_handle* const handle, const size_t bytes) noexcept
{
    return runHeapPointerApi(handle, [bytes](mpcabi_heap_handle& validHandle) {
        return validHandle.heap.malloc(bytes);
    });
}

/// \brief Implements mpcabi_heap_calloc.
extern "C" void* mpcabi_heap_calloc(mpcabi_heap_handle* const handle, const size_t count, const size_t bytes) noexcept
{
    return runHeapPointerApi(handle, [count, bytes](mpcabi_heap_handle& validHandle) {
        return validHandle.heap.calloc(count, bytes);
    });
}

/// \brief Implements mpcabi_heap_free.
extern "C" void mpcabi_heap_free(mpcabi_heap_handle* const handle, void* const pointer) noexcept
{
    if (handle != nullptr)
    {
        handle->heap.free(pointer);
        mpcabi::detail::clearLastError();
    }
    else
    {
        mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::InvalidArgument, "invalid heap handle");
    }
}

/// \brief Implements mpcabi_heap_supports_raw_pointers.
extern "C" int mpcabi_heap_supports_raw_pointers(mpcabi_heap_handle* const handle) noexcept
{
    if (handle == nullptr)
    {
        mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::InvalidArgument, "invalid heap handle");
        return 0;
    }
    mpcabi::detail::clearLastError();
    return handle->heap.supportsRawPointers() ? 1 : 0;
}

/// \brief Implements mpcabi_heap_fixed_base_address.
extern "C" uintptr_t mpcabi_heap_fixed_base_address(mpcabi_heap_handle* const handle) noexcept
{
    if (handle == nullptr)
    {
        mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::InvalidArgument, "invalid heap handle");
        return 0U;
    }
    mpcabi::detail::clearLastError();
    return mpcabi::detail::addressFromPointer(handle->heap.fixedBaseAddress());
}

/// \brief Implements mpcabi_heap_reserved_bytes.
extern "C" size_t mpcabi_heap_reserved_bytes(mpcabi_heap_handle* const handle) noexcept
{
    if (handle == nullptr)
    {
        mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::InvalidArgument, "invalid heap handle");
        return 0U;
    }
    mpcabi::detail::clearLastError();
    return handle->heap.reservedBytes();
}

/// \brief Implements mpcabi_heap_contains.
extern "C" int mpcabi_heap_contains(mpcabi_heap_handle* const handle, const void* const pointer) noexcept
{
    if (handle == nullptr)
    {
        mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::InvalidArgument, "invalid heap handle");
        return 0;
    }
    mpcabi::detail::clearLastError();
    return handle->heap.contains(pointer) ? 1 : 0;
}
