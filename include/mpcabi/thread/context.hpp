// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Advanced support API used by mpcabi.

#pragma once

#include <mpcabi/rpc/ids.hpp>

namespace mpcabi::thread
{

    /// Stores a logical thread identifier used by RPC routing.
    class ThreadContext final
    {
      public:
        /// Creates a thread context with an explicit logical id.
        explicit ThreadContext(mpcabi::LogicalThreadId logicalThreadId) noexcept;

        /// Returns the logical thread id.
        mpcabi::LogicalThreadId logicalThreadId() const noexcept;

      private:
        /// Logical id associated with the current thread.
        mpcabi::LogicalThreadId logicalThreadId_;
    };

    /// Returns the current thread context, creating a default one if needed.
    ThreadContext& currentThreadContext();

    /// Sets the current thread context pointer.
    void setCurrentThreadContext(ThreadContext* context) noexcept;

} // namespace mpcabi::thread
