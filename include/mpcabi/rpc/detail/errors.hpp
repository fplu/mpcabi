// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Failure helpers of the transport: fail<E>() records the last error and throws, rethrowAsRpcError() translates the
/// exception being handled at an rpc entry point.

#pragma once

#include <mpcabi/config.hpp>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/rpc/error.hpp>
#include <string>
#include <utility>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Records `code` and `message` as the calling thread's last error, then throws TError{code, message}. Transport
    /// failures go through it, so the last error is set on failure and never cleared on success. `message` is not null.
    template <typename TError>
    [[noreturn]] void fail(const mpcabi::detail::LastErrorCode code, const char* const message)
    {
        mpcabi::detail::setLastError(code, message);
        throw TError{code, std::string{message}};
    }

    /// fail() with a composed message.
    template <typename TError>
    [[noreturn]] void fail(const mpcabi::detail::LastErrorCode code, const std::string& message)
    {
        mpcabi::detail::setLastError(code, message.c_str());
        throw TError{code, message};
    }

    /// Rethrows the exception being handled as an RpcError and records it as the last error; call it only inside a
    /// catch block. os::Error becomes OsError; std::system_error becomes Exhausted for resource_unavailable_try_again
    /// and OsError otherwise; std::bad_alloc becomes Exhausted; any other std::exception becomes RuntimeError. An
    /// RpcError keeps its type and code, and an exception that does not derive from std::exception passes unchanged.
    [[noreturn]] MPCABI_API void rethrowAsRpcError();

    /// Records the exception being handled as the last error, translated as rethrowAsRpcError() does, and returns its
    /// code; an exception that does not derive from std::exception gives RuntimeError. Call it only inside a catch
    /// block.
    MPCABI_API mpcabi::detail::LastErrorCode recordFailure() noexcept;

    /// Runs `body`, an rpc entry point defined in a header, and returns its result; what it throws leaves through
    /// rethrowAsRpcError(), so an error message that cannot be allocated gives RpcError (Exhausted).
    template <typename TBody>
    decltype(auto) translateErrors(TBody&& body)
    {
        try
        {
            return std::forward<TBody>(body)();
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
