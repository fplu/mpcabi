// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Exceptions of the RPC layer. Every exception that leaves an rpc entry point derives from RpcError.

#pragma once

#include <mpcabi/config.hpp>
#include <mpcabi/last_error.hpp>
#include <stdexcept>
#include <string>

namespace mpcabi::rpc
{
    MPCABI_BEGIN_NAMESPACE

    // C4275: the C++ API needs the compiler and runtime library mpcabi was built with, so the base class is the same in
    // every module.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4275)
#endif
    /// Failure of an rpc entry point. Branch on code(); what() names the object and may change in any release. An
    /// entry point that runs out of memory throws RpcError (Exhausted).
    /// \snippet test_rpc_snippets.cpp errors
    class MPCABI_API RpcError : public std::runtime_error
    {
      public:
        RpcError(LastErrorCode code, const std::string& message);

        LastErrorCode code() const noexcept
        {
            return code_;
        }

      private:
        LastErrorCode code_;
    };

    /// Failure of a stack of call arguments or results. A stack reports no room as Exhausted, and an offset,
    /// alignment or count out of range as InvalidArgument.
    class MPCABI_API StackError final : public RpcError
    {
      public:
        StackError(LastErrorCode code, const std::string& message);
    };

    /// A callback could not be registered, bound or invoked.
    class MPCABI_API CallbackError final : public RpcError
    {
      public:
        CallbackError(LastErrorCode code, const std::string& message);
    };

    /// The connection failed: the peer died or closed it, or this side closed it (Closed), a setup step timed out
    /// (Timeout), or the peers do not match (ProtocolMismatch).
    class MPCABI_API TransportError final : public RpcError
    {
      public:
        TransportError(LastErrorCode code, const std::string& message);
    };

    /// A failure on the peer's side of a call: the remote function or callback handler threw (Remote), or the peer
    /// refused the request, for example at its nesting limit (Exhausted).
    class MPCABI_API RemoteError final : public RpcError
    {
      public:
        /// An error with code Remote.
        explicit RemoteError(const std::string& message);

        RemoteError(LastErrorCode code, const std::string& message);
    };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    inline RpcError::RpcError(const LastErrorCode code, const std::string& message)
        : std::runtime_error{message}, code_{code}
    {
    }

    inline StackError::StackError(const LastErrorCode code, const std::string& message) : RpcError{code, message} {}

    inline CallbackError::CallbackError(const LastErrorCode code, const std::string& message) : RpcError{code, message}
    {
    }

    inline TransportError::TransportError(const LastErrorCode code, const std::string& message)
        : RpcError{code, message}
    {
    }

    inline RemoteError::RemoteError(const std::string& message) : RpcError{LastErrorCode::Remote, message} {}

    inline RemoteError::RemoteError(const LastErrorCode code, const std::string& message) : RpcError{code, message} {}

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc
