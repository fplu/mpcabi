// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements context.cpp.

#include <atomic>
#include <mpcabi/thread/context.hpp>

namespace mpcabi::thread
{
    namespace
    {
        /// Next default logical thread id.
        std::atomic<mpcabi::LogicalThreadId> gNextLogicalThreadId{1U};

        /// Current TLS thread context pointer.
        thread_local ThreadContext* gCurrentThreadContext = nullptr;

        /// Default TLS thread context.
        thread_local ThreadContext gDefaultThreadContext{gNextLogicalThreadId.fetch_add(1U)};
    } // namespace

    /// \brief Implements ThreadContext::ThreadContext.
    ThreadContext::ThreadContext(const mpcabi::LogicalThreadId logicalThreadId) noexcept
        : logicalThreadId_{logicalThreadId}
    {
    }

    /// \brief Implements logicalThreadId.
    mpcabi::LogicalThreadId ThreadContext::logicalThreadId() const noexcept
    {
        return logicalThreadId_;
    }

    /// \brief Implements currentThreadContext.
    ThreadContext& currentThreadContext()
    {
        if (gCurrentThreadContext == nullptr)
        {
            gCurrentThreadContext = &gDefaultThreadContext;
        }
        return *gCurrentThreadContext;
    }

    /// \brief Implements setCurrentThreadContext.
    void setCurrentThreadContext(ThreadContext* const context) noexcept
    {
        gCurrentThreadContext = context;
    }

} // namespace mpcabi::thread
