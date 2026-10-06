// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from error.hpp.

#pragma once

#include <stdexcept>

namespace mpcabi
{

    /// Reports an RPC runtime failure.
    class RpcError : public std::runtime_error
    {
      public:
        /// Creates an RPC error with a static diagnostic message.
        explicit RpcError(const char* message);
    };

    /// Reports stack exhaustion or invalid stack access.
    class StackError final : public RpcError
    {
      public:
        /// Creates a stack error with a static diagnostic message.
        explicit StackError(const char* message);
    };

    /// Reports callback registration, binding, or dispatch failure.
    class CallbackError final : public RpcError
    {
      public:
        /// Creates a callback error with a static diagnostic message.
        explicit CallbackError(const char* message);
    };

    /// Reports shared channel initialization or transport failure.
    class TransportError final : public RpcError
    {
      public:
        /// Creates a transport error with a static diagnostic message.
        explicit TransportError(const char* message);
    };

    inline RpcError::RpcError(const char* const message) : std::runtime_error{message} {}

    inline StackError::StackError(const char* const message) : RpcError{message} {}

    inline CallbackError::CallbackError(const char* const message) : RpcError{message} {}

    inline TransportError::TransportError(const char* const message) : RpcError{message} {}

} // namespace mpcabi
