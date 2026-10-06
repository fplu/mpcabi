// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from wire.hpp.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mpcabi/rpc/ids.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/thread/shared_sync.hpp>

namespace mpcabi
{

    /// Classifies one wire message.
    enum class MessageKind : std::uint32_t
    {
        FunctionCall = 1U,
        CallbackCall = 2U,
        Return = 3U,
        Failure = 4U,
        Stop = 5U
    };

    /// Stores protocol metadata common to every message.
    struct MessageHeader final
    {
        /// Conversation owning the message frame.
        ConversationId conversationId;

        /// Frame carried by this message.
        FrameId frameId;

        /// Parent frame for request messages.
        FrameId parentFrameId;

        /// Frame completed by a return or failure message.
        FrameId responseToFrameId;

        /// Source logical thread identifier.
        LogicalThreadId sourceThreadId;

        /// Destination logical thread identifier.
        LogicalThreadId destinationThreadId;

        /// Wire message kind.
        MessageKind kind;
    };

    /// Identifies a remote callback argument on the wire.
    struct CallbackDescriptor final
    {
        /// Callback type wire name.
        CallbackTypeId typeId;

        /// Callback object identifier in the owner process.
        CallbackObjectId objectId;
    };

    /// Stores one pointer copy attached to a callback invocation.
    struct CallbackPointerCopy final
    {
        /// Original pointer value observed in the callback-calling process.
        std::uintptr_t remoteAddress;

        /// Offset of the copied bytes inside the callback argument stack.
        std::size_t stackOffset;

        /// Number of copied bytes.
        std::size_t byteCount;
    };

    /// Stores one materialized callback slot returned by the remote process.
    struct MaterializedCallback final
    {
        /// Callback type identifier used by both peers.
        CallbackTypeId typeId;

        /// Materialized callback slot index in the remote process.
        CallbackSlotIndex slotIndex;

        /// Remote process function pointer representation.
        std::array<unsigned char, MaxFunctionPointerBytes> function;
    };

    /// Stores one fixed-size wire message.
    struct WireMessage final
    {
        /// Protocol header.
        MessageHeader header;

        /// Function name for function-call messages.
        std::array<char, MaxFunctionNameBytes> functionName;

        /// Callback type wire name for callback-call messages.
        CallbackTypeId callbackTypeId;

        /// Callback object for callback-call messages.
        CallbackObjectId callbackObjectId;

        /// Number of bytes used in the request/argument stack.
        std::size_t argumentBytes;

        /// Low-end byte extent used in the request/argument stack.
        std::size_t argumentTopBytes;

        /// High-end byte extent offset used in the request/argument stack.
        std::size_t argumentBottomOffset;

        /// Number of bytes used in the returned argument stack for copy-back.
        std::size_t returnedArgumentBytes;

        /// Low-end byte extent used in the returned argument stack for copy-back.
        std::size_t returnedArgumentTopBytes;

        /// High-end byte extent offset used in the returned argument stack for copy-back.
        std::size_t returnedArgumentBottomOffset;

        /// Number of bytes used in the return stack.
        std::size_t returnBytes;

        /// Low-end byte extent used in the return stack.
        std::size_t returnTopBytes;

        /// High-end byte extent offset used in the return stack.
        std::size_t returnBottomOffset;

        /// Number of callback pointer copies carried by this message.
        std::size_t callbackPointerCopyCount;

        /// Request or callback argument stack payload.
        std::array<unsigned char, MaxStackBytes> argumentStack;

        /// Returned argument stack payload used by caller copy-back records.
        std::array<unsigned char, MaxStackBytes> returnedArgumentStack;

        /// Return-value stack payload.
        std::array<unsigned char, MaxStackBytes> returnStack;

        /// Pointer copies attached to a callback invocation.
        std::array<CallbackPointerCopy, MaxCallbackPointerCopyCount> callbackPointerCopies;

        /// Small diagnostic string for failure messages.
        std::array<char, 128U> errorText;
    };

    /// Stores one bounded interprocess queue state.
    struct WireQueue final
    {
        /// Process-shared mutex protecting the queue fields.
        thread::SharedPriorityMutexWord mutex;

        /// Signaled when the queue transitions from empty to non-empty.
        thread::SharedConditionVariableWord notEmpty;

        /// Signaled when the queue transitions from full to not-full.
        thread::SharedConditionVariableWord notFull;

        /// Index of the next message to read.
        std::uint32_t head;

        /// Index of the next slot to write.
        std::uint32_t tail;

        /// Number of stored messages.
        std::uint32_t count;

        /// Fixed message ring.
        std::array<WireMessage, MaxQueueMessageCount> messages;
    };

    /// Stores the full shared-memory endpoint state.
    struct ChannelState final
    {
        /// Initialization marker.
        std::atomic<std::uint32_t> magic;

        /// Initialization state used to serialize construction across processes.
        std::atomic<std::uint32_t> initState;

        /// Protocol version expected by the peer.
        std::atomic<std::uint32_t> protocolVersion;

        /// ABI marker used to catch endian/word-size mismatches in the wire format.
        std::atomic<std::uint32_t> abiMarker;

        /// Maximum stack payload supported by the compiled library.
        std::atomic<std::uint32_t> maxStackBytes;

        /// Next globally allocated conversation id.
        std::atomic<ConversationId> nextConversationId;

        /// Next globally allocated frame id.
        std::atomic<FrameId> nextFrameId;

        /// Construction-time queue capacity used by both directions.
        std::atomic<std::uint32_t> queueCapacity;

        /// Set once the client side has permanently closed this session.
        std::atomic<std::uint32_t> clientClosed;

        /// Set once the server side has permanently closed this session.
        std::atomic<std::uint32_t> serverClosed;

        /// Client-to-server message queue.
        WireQueue clientToServer;

        /// Server-to-client message queue.
        WireQueue serverToClient;
    };

    /// Returns true when the message is a request.
    inline bool isRequestKind(const MessageKind kind) noexcept
    {
        return (kind == MessageKind::FunctionCall) || (kind == MessageKind::CallbackCall);
    }

} // namespace mpcabi
