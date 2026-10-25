// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Errors of the shared heap.

#pragma once

#include <mpcabi/config.hpp>
// Heap sources and tests reach mpcabi::detail::LastErrorCode and setLastError() through this header.
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/last_error.hpp>
#include <stdexcept>

namespace mpcabi::heap
{
    MPCABI_BEGIN_NAMESPACE

    // C4275: the C++ API needs the compiler and runtime library mpcabi was built with, so the base class is the same in
    // every module.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4275)
#endif
    /// Failure of a shared-heap operation. code() is InvalidArgument (an argument, an option or the handle is out of
    /// range, or a pointer lies outside the heap), InvalidName, Timeout (the owner was still creating the heap),
    /// Exhausted (no space is left, this process has MaxFaultMappedHeaps heaps open, or memory ran out), OsError (an
    /// operating-system call failed; the message names the object and the call), ProtocolMismatch (another layout
    /// version, data model, limit or base than this process expects, or metadata that failed validation), Abandoned
    /// (the heap was retired, or its owner died while creating it) or RuntimeError.
    class MPCABI_API HeapError final : public std::runtime_error
    {
      public:
        HeapError(const LastErrorCode code, const char* const message) : std::runtime_error{message}, code_{code} {}

        /// An error with code RuntimeError.
        explicit HeapError(const char* const message) : HeapError{LastErrorCode::RuntimeError, message} {}

        LastErrorCode code() const noexcept
        {
            return code_;
        }

      private:
        LastErrorCode code_;
    };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap
