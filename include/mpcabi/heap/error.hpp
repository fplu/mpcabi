// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from error.hpp.

#pragma once

#include <stdexcept>

namespace mpcabi::heap
{

    /// Stable heap error category used for C ABI status/last-error mapping.
    enum class HeapErrorCode
    {
        /// A caller supplied an invalid argument or invalid handle.
        InvalidArgument,

        /// Heap capacity, allocator capacity, or a bounded heap resource was exhausted.
        Exhausted,

        /// Heap creation/opening failed in the operating-system layer.
        OsError,

        /// Existing shared objects do not match the expected layout/protocol.
        ProtocolMismatch,

        /// A generic heap runtime error occurred.
        RuntimeError
    };

    /// Reports a recoverable shared-heap operation failure.
    class HeapError final : public std::runtime_error
    {
      public:
        /// Creates an error with a stable category and diagnostic message.
        HeapError(const HeapErrorCode code, const char* const message) : std::runtime_error{message}, code_{code} {}

        /// Creates a generic runtime heap error.
        explicit HeapError(const char* const message) : HeapError{HeapErrorCode::RuntimeError, message} {}

        /// Returns the stable error category.
        HeapErrorCode code() const noexcept
        {
            return code_;
        }

      private:
        HeapErrorCode code_;
    };

} // namespace mpcabi::heap
