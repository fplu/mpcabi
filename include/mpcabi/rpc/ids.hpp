// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from ids.hpp.

#pragma once

#include <array>
#include <cstdint>
#include <mpcabi/rpc/limits.hpp>

namespace mpcabi
{

    /// Identifies one distributed synchronous call graph.
    using ConversationId = std::uint64_t;

    /// Identifies one request/response frame inside a conversation.
    using FrameId = std::uint64_t;

    /// Identifies one logical RPC thread inside a process.
    using LogicalThreadId = std::uint64_t;

    /// Identifies one locally exported callback object.
    using CallbackObjectId = std::uint64_t;

    /// Identifies one registered callback type in a TypeRegistry by wire-stable name.
    using CallbackTypeId = std::array<char, MaxCallbackTypeNameBytes>;

    /// Identifies one registered callback slot for a callback type.
    using CallbackSlotIndex = std::uint32_t;

    /// Sentinel value used when a frame has no parent.
    static constexpr FrameId NoFrame = 0U;

    /// Sentinel value used when a callback type is null.
    static constexpr CallbackTypeId NoCallbackTypeId{};

    /// Sentinel value used when a callback object is null.
    static constexpr CallbackObjectId NoCallbackObject = 0U;

} // namespace mpcabi
