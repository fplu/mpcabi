// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Error of the thread layer.

#pragma once

#include <mpcabi/config.hpp>
#include <stdexcept>

namespace mpcabi::thread
{
    MPCABI_BEGIN_NAMESPACE

    // C4275: the C++ API needs the compiler and runtime library mpcabi was built with, so the base class is the same in
    // every module.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4275)
#endif
    /// Error raised while creating or opening a synchronization primitive.
    class MPCABI_API SharedSyncError final : public std::runtime_error
    {
      public:
        explicit SharedSyncError(const char* message) : std::runtime_error{message} {}
    };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    MPCABI_END_NAMESPACE
} // namespace mpcabi::thread
