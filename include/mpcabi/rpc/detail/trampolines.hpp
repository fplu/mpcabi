// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// The function pointers of Client::get(): per signature, MPCABI_MAX_FUNCTION_COUNT thunks that forward their index to
/// one call path, and a compiled pool, allocated once and never freed, that binds each index to a (connection, function
/// name). Pools and thunks are header templates, so each module has its own.

#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/callback.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/call_context.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/fingerprint.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <type_traits>
#include <utility>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    class ClientCore;

    /// The trampolines of one signature in one module.
    class TrampolinePool;

    /// What a call through a bound trampoline uses, taken under the pool's mutex: the core it pins, which keeps the
    /// connection, the call context and the function name alive.
    struct TrampolineTarget final
    {
        std::shared_ptr<ClientCore> core;
        Connection* connection;
        CallContext* context;
        const char* name;
    };

    /// A new pool, never freed. Throws RpcError Exhausted when memory runs out.
    MPCABI_API TrampolinePool& createTrampolinePool();

    /// Client::get(): the index of the trampoline of `pool` that calls function `name` on the connection of `core`.
    /// Throws RpcError InvalidName for a null or too long name, TransportError Closed when `core` is null or closed,
    /// and RpcError Exhausted when every trampoline of `pool` is bound.
    MPCABI_API std::size_t bindTrampoline(TrampolinePool& pool, ClientCore* core, const char* name);

    /// The target of trampoline `index` of `pool`. Throws TransportError Closed when the trampoline is free.
    MPCABI_API TrampolineTarget lockTrampoline(TrampolinePool& pool, std::size_t index);

    /// The pool of signature `T`, spelled FunctionTraits<T>::Canonical, in this module.
    template <typename T>
    TrampolinePool& trampolinePool()
    {
        static TrampolinePool& pool = createTrampolinePool();
        return pool;
    }

    /// One call through trampoline `index` of signature `T`: the target, the thread's stacks, the arguments, the
    /// request, the copy-backs and the result.
    template <typename T, typename TResult, typename... TParameters>
    TResult callThrough(const std::size_t index, TParameters&... parameters)
    {
        const TrampolineTarget target = lockTrampoline(trampolinePool<T>(), index);
        CallStacksLease lease = acquireCallStacks(*target.connection);
        CallStacks& stacks = lease.stacks();
        CallWriter writer{stacks.arguments, target.context};
        (writeArgument<TParameters>(writer, parameters), ...);
        const RequestHead head{
            MessageKind::FunctionCall, target.name, nullptr, 0U,
            fingerprint<T>(),          nullptr,     0U,      (writer.copyBackCount() != 0U) ? MessageCopyBack : 0U};
        call(*target.connection, head, stacks.arguments, stacks);
        writer.applyCopyBacks(stacks.returnedArguments);
        if constexpr (std::is_void_v<TResult>)
        {
            return;
        }
        else
        {
            CallReader reader{stacks.result, target.context};
            return readArgument<TResult>(reader);
        }
    }

    /// The call path of signature `T`: a failure throws an RpcError, or, for a noexcept `T`, sets the last error and
    /// gives the CallbackPolicy result. The parameters are the thunk's, by reference, so that no copy can throw outside
    /// the try block.
    template <typename T>
    struct Trampoline;

    template <typename TResult, typename... TParameters>
    struct Trampoline<TResult (*)(TParameters...)> final
    {
        static TResult invoke(const std::size_t index, TParameters&... parameters)
        {
            try
            {
                return callThrough<TResult (*)(TParameters...), TResult, TParameters...>(index, parameters...);
            }
            catch (...)
            {
                rethrowAsRpcError();
            }
        }
    };

    template <typename TResult, typename... TParameters>
    struct Trampoline<TResult (*)(TParameters...) noexcept> final
    {
        static TResult invoke(const std::size_t index, TParameters&... parameters) noexcept
        {
            using Function = TResult (*)(TParameters...) noexcept;
            try
            {
                return callThrough<Function, TResult, TParameters...>(index, parameters...);
            }
            catch (...)
            {
                return failureResult<Function>(recordFailure());
            }
        }
    };

    /// Trampoline `TIndex` of signature `T`. Each thunk passes its own index, so identical-code folding (MSVC
    /// /OPT:ICF) never gives two thunks one address.
    template <typename T, std::size_t TIndex>
    struct Thunk;

    template <typename TResult, typename... TParameters, std::size_t TIndex>
    struct Thunk<TResult (*)(TParameters...), TIndex> final
    {
        static TResult call(TParameters... parameters)
        {
            return Trampoline<TResult (*)(TParameters...)>::invoke(TIndex, parameters...);
        }
    };

    template <typename TResult, typename... TParameters, std::size_t TIndex>
    struct Thunk<TResult (*)(TParameters...) noexcept, TIndex> final
    {
        static TResult call(TParameters... parameters) noexcept
        {
            return Trampoline<TResult (*)(TParameters...) noexcept>::invoke(TIndex, parameters...);
        }
    };

    /// The MaxFunctionCount thunks of signature `T`, indexed like the slots of its pool.
    template <typename T, typename TIndexes = std::make_index_sequence<MaxFunctionCount>>
    struct ThunkTable;

    template <typename T, std::size_t... TIndexes>
    struct ThunkTable<T, std::index_sequence<TIndexes...>> final
    {
        static constexpr std::array<T, sizeof...(TIndexes)> thunks{{&Thunk<T, TIndexes>::call...}};
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
