// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <exception>
#include <mpcabi/os/error.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <new>
#include <system_error>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    void rethrowAsRpcError()
    {
        using mpcabi::detail::LastErrorCode;
        try
        {
            throw;
        }
        catch (const RpcError& error)
        {
            // Thrown without fail(), for example by SharedStack: record it now.
            mpcabi::detail::setLastError(error.code(), error.what());
            throw;
        }
        catch (const mpcabi::os::Error& error)
        {
            fail<RpcError>(LastErrorCode::OsError, error.what());
        }
        catch (const std::system_error& error)
        {
            // std::thread reports a failed thread start this way.
            const bool exhausted = error.code() == std::errc::resource_unavailable_try_again;
            fail<RpcError>(exhausted ? LastErrorCode::Exhausted : LastErrorCode::OsError, error.what());
        }
        catch (const std::bad_alloc&)
        {
            fail<RpcError>(LastErrorCode::Exhausted, "out of memory");
        }
        catch (const std::exception& error)
        {
            fail<RpcError>(LastErrorCode::RuntimeError, error.what());
        }
    }

    mpcabi::detail::LastErrorCode recordFailure() noexcept
    {
        using mpcabi::detail::LastErrorCode;
        try
        {
            rethrowAsRpcError();
        }
        catch (const RpcError& error)
        {
            return error.code();
        }
        catch (const std::bad_alloc&)
        {
            // The translation itself ran out of memory.
            mpcabi::detail::setLastError(LastErrorCode::Exhausted, "out of memory");
            return LastErrorCode::Exhausted;
        }
        catch (...)
        {
            mpcabi::detail::setLastError(LastErrorCode::RuntimeError, "an exception that is not a std::exception");
            return LastErrorCode::RuntimeError;
        }
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
