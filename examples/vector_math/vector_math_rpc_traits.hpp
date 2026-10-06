// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief RPC transfer traits for the vector-math example wire ABI.

#pragma once

#include "vector_math.hpp"

#include <cstdint>
#include <mpcabi/rpc.hpp>

namespace mpcabi
{
    template <>
    struct IpcTypeTraits<vector_math::VectorFile>
    {
        static constexpr TransferKind Kind = TransferKind::Handle;
    };

    template <>
    struct IpcTypeTraits<const std::uint32_t*>
    {
        static constexpr TransferKind Kind = TransferKind::Handle;
    };
} // namespace mpcabi
