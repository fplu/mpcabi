// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares shared RPC option validation helpers.

#pragma once

#include <cstddef>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>

namespace mpcabi::detail
{

    /// Verifies and returns a supported logical stack payload capacity.
    inline std::size_t checkedStackBytes(const std::size_t stackBytes)
    {
        if (stackBytes == 0U)
        {
            throw RpcError{"requested stack size must be non-zero"};
        }
        if (stackBytes > MaxStackBytes)
        {
            throw RpcError{"requested stack size exceeds MaxStackBytes"};
        }
        return stackBytes;
    }

    /// Verifies and returns a supported RPC session queue capacity.
    inline std::size_t checkedSessionQueueCapacity(const std::size_t queueCapacity)
    {
        if ((queueCapacity == 0U) || (queueCapacity > MaxQueueMessageCount))
        {
            throw RpcError{"queue capacity is outside supported bounds"};
        }
        return queueCapacity;
    }

} // namespace mpcabi::detail
