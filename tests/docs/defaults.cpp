// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The runtime defaults of docs/reference/limits.md. scripts/check_docs.py compares the page with the row and value of
// each MPCABI_DOC_DEFAULT, and this test compares the value with the default-constructed options.

#include <gtest/gtest.h>
#include <mpcabi/c_api.h>
#include <mpcabi/heap.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc.hpp>
#include <stdexcept>
#include <string>

// `value` is the number in the field's unit, or nullptr or an enumerator.
#define MPCABI_DOC_DEFAULT(row, expression, value)                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!((expression) == (value)))                                                                                \
        {                                                                                                              \
            throw std::runtime_error{std::string{"the default of "} + (row) + " is not the documented value"};         \
        }                                                                                                              \
    } while (false)

namespace
{
    using namespace mpcabi;

    TEST(DocDefaults, ConnectOptions)
    {
        const rpc::ConnectOptions options{};
        MPCABI_DOC_DEFAULT("ConnectOptions::handshakeTimeout", options.handshakeTimeout.count(), 10000);
        MPCABI_DOC_DEFAULT("ConnectOptions::livenessPeriod", options.livenessPeriod.count(), 1000);
    }

    TEST(DocDefaults, ServerOptions)
    {
        const rpc::ServerOptions options{};
        // An MPCABI_MAX_STACK_BYTES below 64 KiB lowers it (rpc::DefaultStackBytes).
        if constexpr (rpc::MaxStackBytes >= 65536U)
        {
            MPCABI_DOC_DEFAULT("ServerOptions::stackBytes", options.stackBytes, 65536U);
        }
        MPCABI_DOC_DEFAULT("ServerOptions::handshakeTimeout", options.handshakeTimeout.count(), 10000);
        MPCABI_DOC_DEFAULT("ServerOptions::livenessPeriod", options.livenessPeriod.count(), 1000);
        MPCABI_DOC_DEFAULT("ServerOptions::maxLinksPerConnection", options.maxLinksPerConnection, 256U);
        MPCABI_DOC_DEFAULT("ServerOptions::maxResponderThreads", options.maxResponderThreads, 4096U);
    }

    TEST(DocDefaults, ThreadOptions)
    {
        const rpc::ThreadOptions options{};
        MPCABI_DOC_DEFAULT("ThreadOptions::stackBytes", options.stackBytes, 0U);
    }

    TEST(DocDefaults, ObjectAccess)
    {
        const os::ObjectAccess access{};
        MPCABI_DOC_DEFAULT("ObjectAccess::objectNamespace", access.objectNamespace, os::ObjectNamespace::Local);
        MPCABI_DOC_DEFAULT("ObjectAccess::windowsSecurityDescriptor", access.windowsSecurityDescriptor, nullptr);
        MPCABI_DOC_DEFAULT("ObjectAccess::posixMode", access.posixMode, 0600U);
    }

    TEST(DocDefaults, HeapOptions)
    {
        const heap::HeapOptions options{};
        MPCABI_DOC_DEFAULT("HeapOptions::fixedBaseAddress", options.fixedBaseAddress, nullptr);
        MPCABI_DOC_DEFAULT("HeapOptions::openTimeout", options.openTimeout.count(), 5000);
    }

    TEST(DocDefaults, CHeapOptions)
    {
        mpcabi_heap_options options;
        ASSERT_EQ(mpcabi_heap_options_init(&options, sizeof options), mpcabi_status_ok);
        MPCABI_DOC_DEFAULT("mpcabi_heap_options.fixed_base_address", options.fixed_base_address, 0U);
        MPCABI_DOC_DEFAULT("mpcabi_heap_options.windows_security_descriptor", options.windows_security_descriptor,
                           nullptr);
        MPCABI_DOC_DEFAULT("mpcabi_heap_options.windows_global_namespace", options.windows_global_namespace, 0U);
        MPCABI_DOC_DEFAULT("mpcabi_heap_options.posix_mode", options.posix_mode, 0600U);
        MPCABI_DOC_DEFAULT("mpcabi_heap_options.open_timeout_ms", options.open_timeout_ms, 5000U);
        MPCABI_DOC_DEFAULT("mpcabi_heap_options.reserved", options.reserved, 0U);
    }

    TEST(DocDefaults, SharedMemoryOptions)
    {
        const os::SharedMemoryOptions options{};
        MPCABI_DOC_DEFAULT("SharedMemoryOptions::preallocate", options.preallocate, true);
        MPCABI_DOC_DEFAULT("SharedMemoryOptions::keepDescriptor", options.keepDescriptor, false);
    }
} // namespace
