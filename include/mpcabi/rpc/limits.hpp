// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// RPC limits. The configurable ones come from <mpcabi/config.hpp>.

#pragma once

#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/version.hpp>

namespace mpcabi::rpc
{
    MPCABI_BEGIN_NAMESPACE

    /// Upper bound of a stack size (MPCABI_MAX_STACK_BYTES): the capacity of a stack and a negotiated link stack size
    /// never exceed it. It sizes no buffer.
    static constexpr std::size_t MaxStackBytes = static_cast<std::size_t>(MPCABI_MAX_STACK_BYTES);

    // Stack sizes travel as 32-bit values in the shared layouts, and a mailbox holds two stacks.
    static_assert(MaxStackBytes <= (std::size_t{1U} << 30U), "MaxStackBytes must be at most 1 GiB");

    /// Default stack size: 64 KiB, or MaxStackBytes rounded down to a multiple of 64 when that is smaller, so the
    /// default always passes validation.
    static constexpr std::size_t DefaultStackBytes =
        (MaxStackBytes < 65536U) ? (MaxStackBytes & ~std::size_t{63U}) : std::size_t{65536U};

    /// Largest alignment of a value in a stack.
    static constexpr std::size_t MaxStackAlignment = 64U;

    /// Most bytes of a function pointer representation.
    static constexpr std::size_t MaxFunctionPointerBytes = 32U;

    /// Most bytes of a function name, terminator included (MPCABI_MAX_FUNCTION_NAME_BYTES).
    static constexpr std::size_t MaxFunctionNameBytes = MPCABI_MAX_FUNCTION_NAME_BYTES;

    /// Most bytes of an endpoint name, terminator included (MPCABI_MAX_OBJECT_NAME_BYTES).
    static constexpr std::size_t MaxEndpointNameBytes = MPCABI_MAX_OBJECT_NAME_BYTES;

    /// Most entries of one function collection (MPCABI_MAX_FUNCTION_COUNT).
    static constexpr std::size_t MaxFunctionCount = MPCABI_MAX_FUNCTION_COUNT;

    /// Most bytes of a callback type's wire name, terminator included (MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES).
    static constexpr std::size_t MaxCallbackTypeNameBytes = MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES;

    /// Most callback types that one FunctionCollection declares, one Client registers, and the Servers of a process
    /// bind (MPCABI_MAX_CALLBACK_TYPE_COUNT).
    static constexpr std::size_t MaxCallbackTypeCount = MPCABI_MAX_CALLBACK_TYPE_COUNT;

    /// Largest stub count N of a CallbackStubSet (MPCABI_MAX_CALLBACK_SLOT_COUNT).
    static constexpr std::size_t MaxCallbackSlotCount = MPCABI_MAX_CALLBACK_SLOT_COUNT;

    /// Most callback registrations of one Client (MPCABI_MAX_CALLBACK_OBJECT_COUNT).
    static constexpr std::size_t MaxCallbackObjectCount = MPCABI_MAX_CALLBACK_OBJECT_COUNT;

    /// Most pointer copies attached to one callback invocation (MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT).
    static constexpr std::size_t MaxCallbackPointerCopyCount = MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT;

    /// Maximum nesting depth of calls on one thread (MPCABI_MAX_FRAME_DEPTH).
    static constexpr std::size_t MaxFrameDepth = MPCABI_MAX_FRAME_DEPTH;

    /// Default of ConnectOptions::handshakeTimeout and ServerOptions::handshakeTimeout, in milliseconds.
    static constexpr std::uint32_t DefaultHandshakeTimeoutMs = 10000U;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc
