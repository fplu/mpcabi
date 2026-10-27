// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Callbacks: the server's stub sets, which give the pointers that clients' callbacks travel as (CallbackStubSet,
/// CallbackStubs, CopyCString), what a client's handler gets with the arguments (CallbackCall, ByteView), the guard
/// that ends a client's registration (CallbackGuard), and CallbackPolicy, what a noexcept function pointer of mpcabi
/// returns when its call fails.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/call_context.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/fingerprint.hpp>
#include <mpcabi/rpc/detail/function_traits.hpp>
#include <mpcabi/rpc/detail/stack.hpp>
#include <mpcabi/rpc/detail/stubs.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace mpcabi::rpc
{
    MPCABI_BEGIN_NAMESPACE

    /// The value that a failed call gives the error type `E` of a C API, unless the call has a stand-in
    /// (Client::get): a call through a noexcept function pointer, or a server's callback stub, writes it through every
    /// non-null `E*` parameter and returns it when its result type is `E`. Specialize it in namespace mpcabi::rpc with
    /// a `static E onFailure(LastErrorCode code) noexcept`, for an enum, a class or a pointer to one. For the result,
    /// a CallbackPolicy specialization of the pointer type takes precedence.
    /// \snippet errors.cpp failure-value
    template <typename E>
    struct FailureValue
    {
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    template <typename E, typename = void>
    struct DeclaresFailureValue : std::false_type
    {
    };

    template <typename E>
    struct DeclaresFailureValue<E, std::void_t<decltype(FailureValue<E>::onFailure(LastErrorCode::None))>>
        : std::true_type
    {
    };

    template <typename E>
    inline constexpr bool IsDistinctType = std::is_enum_v<E> || std::is_class_v<E> || std::is_union_v<E>;

    /// Whether FailureValue<E> declares onFailure().
    template <typename E>
    constexpr bool hasFailureValue() noexcept
    {
        if constexpr (DeclaresFailureValue<E>::value)
        {
            static_assert(IsDistinctType<E> ||
                              (std::is_pointer_v<E> && IsDistinctType<std::remove_cv_t<std::remove_pointer_t<E>>>),
                          "FailureValue<E> needs an enum, a class or a pointer to one; give an int or long status a "
                          "stand-in instead");
            static_assert(noexcept(FailureValue<E>::onFailure(LastErrorCode::None)),
                          "FailureValue::onFailure must be noexcept");
            return true;
        }
        else
        {
            return false;
        }
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail

namespace mpcabi::rpc
{
    MPCABI_BEGIN_NAMESPACE

    /// What a call through a noexcept function pointer of type `T` (Client::get) returns when it fails without a
    /// stand-in, after the failure was recorded as the thread's last error; so does a server's callback pointer of type
    /// `T` (CallbackStubSet) when the call of the client's handler fails. Specialize it in namespace mpcabi::rpc with a
    /// `static R onFailure(LastErrorCode code, const char* message) noexcept`.
    /// \snippet test_rpc_snippets.cpp policy
    template <typename T>
    struct CallbackPolicy
    {
        /// \param code the failure, which lastErrorCode() also returns
        /// \param message its text, as lastErrorMessage() returns it
        /// \return FailureValue<R>::onFailure(code) when the result type R of `T` has a FailureValue, else a
        /// value-initialized R
        static typename detail::FunctionTraits<T>::Result onFailure([[maybe_unused]] const LastErrorCode code,
                                                                    [[maybe_unused]] const char* const message) noexcept
        {
            using Result = typename detail::FunctionTraits<T>::Result;
            if constexpr (detail::hasFailureValue<Result>())
            {
                return FailureValue<Result>::onFailure(code);
            }
            else
            {
                return Result();
            }
        }
    };

    class TypeRegistration;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Writes FailureValue<E> through `parameter` when it is a non-null E* and E has one.
    template <typename TParameter>
    void writeFailureValue([[maybe_unused]] const LastErrorCode code, [[maybe_unused]] TParameter& parameter) noexcept
    {
        if constexpr (std::is_pointer_v<TParameter>)
        {
            using Pointee = std::remove_pointer_t<TParameter>;
            if constexpr (hasFailureValue<Pointee>())
            {
                if (parameter != nullptr)
                {
                    *parameter = FailureValue<Pointee>::onFailure(code);
                }
            }
        }
    }

    /// The result of a failed call through a noexcept `T` without a stand-in, whose failure was recorded as the last
    /// error with `code`: writes the FailureValue of the out-parameters among `parameters`, then gives the
    /// CallbackPolicy value.
    template <typename T, typename... TParameters>
    typename FunctionTraits<T>::Result failureResult(const LastErrorCode code, TParameters&... parameters) noexcept
    {
        static_assert(noexcept(CallbackPolicy<T>::onFailure(code, "")), "CallbackPolicy::onFailure must be noexcept");
        (writeFailureValue(code, parameters), ...);
        return CallbackPolicy<T>::onFailure(code, mpcabi::lastErrorMessage());
    }

    /// The result of a failed call through a noexcept `T`, whose failure was recorded as the last error with `code`:
    /// what `standIn` returns for `parameters`, which it gets by move, else failureResult().
    template <typename T, typename... TParameters>
    typename FunctionTraits<T>::Result standInResult(const T standIn, const LastErrorCode code,
                                                     TParameters&... parameters) noexcept
    {
        if (standIn != nullptr)
        {
            return standIn(std::move(parameters)...);
        }
        return failureResult<T>(code, parameters...);
    }

    template <typename THeap, typename = void>
    struct HasContains : std::false_type
    {
    };

    template <typename THeap>
    struct HasContains<THeap,
                       std::void_t<decltype(std::declval<const THeap&>().contains(static_cast<const void*>(nullptr)))>>
        : std::true_type
    {
    };

    template <typename T>
    inline constexpr bool IsCString = std::is_same_v<T, char*> || std::is_same_v<T, const char*>;

    /// Whether parameter `TParameter` of the callback type `T` can take a CopyCString.
    template <typename T, std::size_t TParameter>
    constexpr bool isCStringParameter() noexcept
    {
        if constexpr (TParameter < FunctionTraits<T>::Arity)
        {
            return (TParameter < 64U) &&
                   IsCString<std::tuple_element_t<TParameter, typename FunctionTraits<T>::Parameters>>;
        }
        else
        {
            return false;
        }
    }

    /// Writes the stubs `TIndexes` of the callback type `T`.
    template <typename T, std::size_t... TIndexes>
    void writeStubs(FunctionBytes* destination, std::index_sequence<TIndexes...> indexes) noexcept;

    class ClientCore;

    /// CallbackGuard::reset(): unregisters the registration `objectId` of `core`, while the core lives, as
    /// Client::unregisterCallback() does.
    MPCABI_API void releaseCallback(const std::weak_ptr<ClientCore>& core, std::uint64_t objectId) noexcept;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail

namespace mpcabi::rpc
{
    MPCABI_BEGIN_NAMESPACE

    /// Bytes of a copy that CallbackCall::copyBuffer() found.
    struct ByteView final
    {
        const unsigned char* data;
        std::size_t size;
    };

    /// What a client's callback handler gets before the arguments: the copies of C strings that the server attached
    /// (CopyCString), and checks for the pointer arguments, which hold the server's addresses as they are.
    /// \par Thread safety
    /// Valid only inside the handler that received it, on its thread.
    /// \par Trust
    /// mpcabi never reads what a pointer argument points to. A copy holds what the server's string held; a pointer
    /// that resolve() accepts lies in a heap that both processes map; raw() vouches for nothing ("SECURITY.md, Trust
    /// model").
    /// \snippet test_rpc_snippets.cpp callback
    class CallbackCall final
    {
      public:
        CallbackCall(const CallbackCall&) = delete;
        CallbackCall& operator=(const CallbackCall&) = delete;
        CallbackCall(CallbackCall&&) = delete;
        CallbackCall& operator=(CallbackCall&&) = delete;
        ~CallbackCall() = default;

        /// Whether the server attached a copy of what `pointer` points to.
        bool isRemoteCopyAvailable(const void* const pointer) const noexcept
        {
            return findCopy(pointer) != nullptr;
        }

        /// The first `byteCount` bytes of the copy attached for `pointer`.
        /// \return a view into the arguments of the call, valid until the handler returns
        /// \throws CallbackError (InvalidArgument) when no copy is attached for `pointer` or it holds fewer bytes
        ByteView copyBuffer(const void* const pointer, const std::size_t byteCount) const
        {
            return detail::translateErrors(
                [this, pointer, byteCount]
                {
                    ByteView view{};
                    if (!tryCopyBuffer(pointer, byteCount, view))
                    {
                        detail::fail<CallbackError>(LastErrorCode::InvalidArgument,
                                                    "no copy of " + std::to_string(byteCount) +
                                                        " bytes is attached for the pointer");
                    }
                    return view;
                });
        }

        /// copyBuffer() that returns false instead of throwing, with `view` empty.
        [[nodiscard]] bool tryCopyBuffer(const void* const pointer, const std::size_t byteCount,
                                         ByteView& view) const noexcept
        {
            view = ByteView{nullptr, 0U};
            const detail::WirePointerCopy* const copy = findCopy(pointer);
            const unsigned char* const bytes = ((copy != nullptr) && (byteCount <= copy->byteCount))
                                                   ? copied<unsigned char>(*copy, byteCount)
                                                   : nullptr;
            if (bytes == nullptr)
            {
                return false;
            }
            view = ByteView{bytes, byteCount};
            return true;
        }

        /// The copy of the C string `text` that the server attached (CopyCString), whose last byte is checked to be
        /// the terminator.
        /// \return a string in the arguments of the call, valid until the handler returns; null for a null `text`
        /// \throws CallbackError (InvalidArgument) when no copy is attached for `text` or it does not end with the
        /// terminator
        const char* copyCString(const char* const text) const
        {
            return detail::translateErrors(
                [this, text]
                {
                    const char* copy = nullptr;
                    if (!tryCopyCString(text, copy))
                    {
                        detail::fail<CallbackError>(LastErrorCode::InvalidArgument,
                                                    "no terminated copy is attached for the string; the server's "
                                                    "CallbackStubSet needs a CopyCString for its parameter");
                    }
                    return copy;
                });
        }

        /// copyCString() that returns false instead of throwing, with `copy` null.
        [[nodiscard]] bool tryCopyCString(const char* const text, const char*& copy) const noexcept
        {
            copy = nullptr;
            if (text == nullptr)
            {
                return true;
            }
            const detail::WirePointerCopy* const found = findCopy(text);
            const char* const bytes =
                ((found != nullptr) && (found->byteCount != 0U)) ? copied<char>(*found, found->byteCount) : nullptr;
            if ((bytes == nullptr) || (bytes[found->byteCount - 1U] != '\0'))
            {
                return false;
            }
            copy = bytes;
            return true;
        }

        /// `pointer`, once `heap` says that it lies in one of its segments, mapped in this process or not: the server
        /// passed memory of a heap that both processes map. Only the address itself is checked.
        /// \param pointer null gives null
        /// \param heap a heap::SharedHeap, or a heap::ServerHeap or heap::ClientHeap
        /// \throws CallbackError (InvalidArgument) when `pointer` lies outside the heap
        template <typename T, typename THeap>
        T* resolve(T* const pointer, const THeap& heap) const
        {
            return detail::translateErrors(
                [this, pointer, &heap]
                {
                    T* resolved = nullptr;
                    if (!tryResolve(pointer, heap, resolved))
                    {
                        detail::fail<CallbackError>(LastErrorCode::InvalidArgument,
                                                    "the pointer lies outside the segments of the heap");
                    }
                    return resolved;
                });
        }

        /// resolve() that returns false instead of throwing, with `resolved` null.
        template <typename T, typename THeap>
        [[nodiscard]] bool tryResolve(T* const pointer, const THeap& heap, T*& resolved) const noexcept
        {
            resolved = nullptr;
            if ((pointer != nullptr) && (!isSharedHeap(heap, pointer)))
            {
                return false;
            }
            resolved = pointer;
            return true;
        }

        /// `pointer` as the server passed it, unchecked: the handler vouches that it is valid in this process.
        template <typename T>
        T* raw(T* const pointer) const noexcept
        {
            return pointer;
        }

        /// Whether `pointer` lies in a segment of `heap`, mapped in this process or not.
        /// \param heap a heap::SharedHeap, or a heap::ServerHeap or heap::ClientHeap
        /// \param pointer any address
        template <typename THeap>
        bool isSharedHeap(const THeap& heap, const void* const pointer) const noexcept
        {
            if constexpr (detail::HasContains<THeap>::value)
            {
                return heap.contains(pointer);
            }
            else
            {
                return heap.heap().contains(pointer);
            }
        }

      private:
        friend struct detail::CallbackAccess;

        CallbackCall(const detail::SharedStack& arguments, const detail::WirePointerCopy* const copies,
                     const std::uint32_t copyCount) noexcept
            : arguments_{arguments}, copies_{copies}, copyCount_{copyCount}
        {
        }

        const detail::WirePointerCopy* findCopy(const void* const pointer) const noexcept
        {
            if (pointer == nullptr)
            {
                return nullptr;
            }
            const auto address = static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(pointer));
            for (std::uint32_t index = 0U; index < copyCount_; ++index)
            {
                if (copies_[index].remoteAddress == address)
                {
                    return &copies_[index];
                }
            }
            return nullptr;
        }

        /// The `count` elements of `copy` in the arguments; null when they lie outside the received data.
        template <typename T>
        const T* copied(const detail::WirePointerCopy& copy, const std::size_t count) const noexcept
        {
            try
            {
                return arguments_.unsafePointer<T>(detail::StackOffset{copy.stackOffset}, count);
            }
            catch (const StackError&)
            {
                return nullptr;
            }
        }

        const detail::SharedStack& arguments_;

        /// From the validated header of the request: at most MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT, each inside the
        /// stack.
        const detail::WirePointerCopy* copies_;
        std::uint32_t copyCount_;
    };

    /// In a CallbackStubSet: parameter `TParameter` (from 0) of the callback type, a char* or const char*, travels
    /// with a copy of its string, terminator included, which the handler reads with CallbackCall::copyCString().
    template <std::size_t TParameter>
    struct CopyCString final
    {
    };

    /// `TCount` server-side stubs of the callback type `T`, under the wire name that clients register `T` with. A
    /// client's registration binds a free stub to its handler; the server's functions receive the stub for the
    /// callback, and a call of the stub runs the handler, nested in a call of that client or later from any thread.
    /// A failed call records the failure as the last error, writes the FailureValue of its out-parameters and returns
    /// CallbackPolicy<T>::onFailure(): Remote when the handler threw, Closed once its registration ended. Arguments
    /// travel as calls send them, pointers as they are; only the strings of the parameters that a CopyCString names
    /// travel with a copy.
    /// \par Lifetime
    /// The first Server that binds `T` fixes its wire name and CopyCString list for the life of the process, and the
    /// capacity of `T` is the largest `TCount` bound since: the registrations of `T` at once across all connections
    /// and servers of the process. One module declares each callback type. Once its registration ended (its client
    /// unregistered it or closed), a stub calls no handler until a later registration takes it, as late as possible.
    /// \snippet test_rpc_snippets.cpp callback
    template <typename T, std::size_t TCount>
    class CallbackStubSet final
    {
      public:
        /// \param name the wire name of `T`, shorter than MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES; copied
        /// \param copies the C string parameters whose strings travel with a copy
        /// \throws CallbackError (InvalidName) for a null or too long name
        template <std::size_t... TParameters>
        explicit CallbackStubSet(const char* const name, [[maybe_unused]] const CopyCString<TParameters>... copies)
            : record_{&detail::TypeKey<T>::object,
                      &detail::stubTable<T>,
                      &writeStubs,
                      validName(name),
                      detail::fingerprint<T>(),
                      (std::uint64_t{0U} | ... | (std::uint64_t{1U} << TParameters)),
                      TCount}
        {
            static_assert(detail::IsFunctionPointer<T>, "a callback type is a function pointer type");
            static_assert((TCount >= 1U) && (TCount <= MaxCallbackSlotCount),
                          "CallbackStubSet<T, N> needs 1 <= N <= MPCABI_MAX_CALLBACK_SLOT_COUNT");
            static_assert(sizeof...(TParameters) <= MaxCallbackPointerCopyCount,
                          "more CopyCString than MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT");
            static_assert((detail::isCStringParameter<T, TParameters>() && ...),
                          "CopyCString<I> needs parameter I of type char* or const char*");
        }

      private:
        friend class CallbackStubs;
        friend class TypeRegistration;

        static std::string validName(const char* const name)
        {
            try
            {
                if ((name == nullptr) || (std::char_traits<char>::length(name) >= MaxCallbackTypeNameBytes))
                {
                    detail::fail<CallbackError>(LastErrorCode::InvalidName,
                                                "a callback type name must not be null and must be shorter than "
                                                "MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES = " +
                                                    std::to_string(MaxCallbackTypeNameBytes) + " bytes");
                }
                return std::string{name};
            }
            catch (...)
            {
                detail::rethrowAsRpcError();
            }
        }

        static void writeStubs(detail::FunctionBytes* const destination) noexcept
        {
            detail::writeStubs<T>(destination, std::make_index_sequence<TCount>{});
        }

        detail::StubSetRecord record_;
    };

    /// The stub sets of a Server (ServerOptions::callbackStubs).
    class CallbackStubs final
    {
      public:
        CallbackStubs() noexcept = default;

        /// \param sets CallbackStubSet objects, copied
        template <typename... TSets>
        explicit CallbackStubs(const TSets&... sets)
        {
            try
            {
                sets_ = {sets.record_...};
            }
            catch (...)
            {
                detail::rethrowAsRpcError();
            }
        }

      private:
        friend struct detail::CallbackAccess;

        std::vector<detail::StubSetRecord> sets_;
    };

    class Client;

    /// A registration of Client::registerCallbackWithGuard(), which reset() and the destructor end as
    /// Client::unregisterCallback() does.
    /// \par Thread safety
    /// One thread at a time.
    /// \par Lifetime
    /// Holds no reference to the Client, which may move.
    /// \snippet test_rpc_snippets.cpp guard
    template <typename T>
    class [[nodiscard]] CallbackGuard final
    {
      public:
        /// An empty guard.
        CallbackGuard() noexcept = default;

        /// Calls reset().
        ~CallbackGuard()
        {
            reset();
        }

        CallbackGuard(const CallbackGuard&) = delete;
        CallbackGuard& operator=(const CallbackGuard&) = delete;

        /// Takes over the registration of `other`, which becomes empty.
        CallbackGuard(CallbackGuard&& other) noexcept
            : core_{std::move(other.core_)}, objectId_{std::exchange(other.objectId_, 0U)},
              callback_{std::exchange(other.callback_, nullptr)}
        {
        }

        /// Calls reset(), then takes over the registration of `other`, which becomes empty.
        CallbackGuard& operator=(CallbackGuard&& other) noexcept
        {
            if (this != &other)
            {
                reset();
                core_ = std::move(other.core_);
                objectId_ = std::exchange(other.objectId_, 0U);
                callback_ = std::exchange(other.callback_, nullptr);
            }
            return *this;
        }

        /// The server's stub, as Client::registerCallback() returns it; null for an empty guard.
        T get() const noexcept
        {
            return callback_;
        }

        /// Ends the registration as Client::unregisterCallback() does, unless the guard is empty or its Client is
        /// closed or gone, and empties the guard.
        /// \par Blocking
        /// As Client::unregisterCallback().
        void reset() noexcept
        {
            if (objectId_ != 0U)
            {
                detail::releaseCallback(core_, objectId_);
            }
            core_.reset();
            objectId_ = 0U;
            callback_ = nullptr;
        }

      private:
        friend class Client;

        CallbackGuard(std::weak_ptr<detail::ClientCore> core, const std::uint64_t objectId, const T callback) noexcept
            : core_{std::move(core)}, objectId_{objectId}, callback_{callback}
        {
        }

        std::weak_ptr<detail::ClientCore> core_;

        /// 0 in an empty guard: object ids start at 1.
        std::uint64_t objectId_ = 0U;

        T callback_ = nullptr;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Pushes the string of the C string parameter `parameter` when `copyMask` names it, and records its copy.
    template <typename TParameter>
    void attachCString([[maybe_unused]] CallWriter& writer, [[maybe_unused]] const std::uint64_t copyMask,
                       [[maybe_unused]] const std::size_t parameter, [[maybe_unused]] const TParameter& value,
                       [[maybe_unused]] WirePointerCopy* const copies, [[maybe_unused]] std::uint32_t& copyCount)
    {
        if constexpr (IsCString<TParameter>)
        {
            if ((parameter >= 64U) || (((copyMask >> parameter) & 1U) == 0U) || (value == nullptr))
            {
                return;
            }
            const std::size_t bytes = std::strlen(value) + 1U;
            const RemoteStackAddress<char> address = writer.pushArray(value, bytes);
            // A stack holds at most 1 GiB (MaxStackBytes), so its offsets and sizes fit 32 bits.
            copies[copyCount] =
                WirePointerCopy{static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(value)),
                                static_cast<std::uint32_t>(address.offset()), static_cast<std::uint32_t>(bytes)};
            ++copyCount;
        }
    }

    /// One call through stub `index` of the callback type `T`: the target, the thread's stacks, the arguments, the
    /// copies of their C strings, the request, the copy-backs and the result.
    template <typename T, typename TResult, typename... TParameters>
    TResult callStub(const std::size_t index, TParameters&... parameters)
    {
        const StubTarget target = lockStub(stubTable<T>(), index);
        CallStacksLease lease = acquireCallStacks(*target.connection);
        CallStacks& stacks = lease.stacks();
        CallWriter writer{stacks.arguments, target.context};
        (writeArgument<TParameters>(writer, parameters), ...);
        // Sized by the C string parameters of T, never by a limit.
        std::array<WirePointerCopy, (std::size_t{0U} + ... + (IsCString<TParameters> ? 1U : 0U))> copies{};
        std::uint32_t copyCount = 0U;
        std::size_t parameter = 0U;
        (attachCString(writer, target.copyMask, parameter++, parameters, copies.data(), copyCount), ...);
        static_cast<void>(parameter);
        const RequestHead head{MessageKind::CallbackCall,
                               nullptr,
                               target.wireName,
                               target.objectId,
                               fingerprint<T>(),
                               copies.data(),
                               copyCount,
                               (writer.copyBackCount() != 0U) ? MessageCopyBack : 0U};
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

    /// Stub `TIndex` of the callback type `T`: it never throws, records a failure as the last error and returns the
    /// CallbackPolicy result. Each stub passes its own index, so identical-code folding never gives two stubs one
    /// address.
    template <typename T, std::size_t TIndex>
    struct CallbackStub;

    template <typename TResult, typename... TParameters, std::size_t TIndex>
    struct CallbackStub<TResult (*)(TParameters...), TIndex> final
    {
        static TResult call(TParameters... parameters) noexcept
        {
            using Function = TResult (*)(TParameters...);
            try
            {
                return callStub<Function, TResult, TParameters...>(TIndex, parameters...);
            }
            catch (...)
            {
                return failureResult<Function>(recordFailure(), parameters...);
            }
        }
    };

    template <typename TResult, typename... TParameters, std::size_t TIndex>
    struct CallbackStub<TResult (*)(TParameters...) noexcept, TIndex> final
    {
        static TResult call(TParameters... parameters) noexcept
        {
            using Function = TResult (*)(TParameters...) noexcept;
            try
            {
                return callStub<Function, TResult, TParameters...>(TIndex, parameters...);
            }
            catch (...)
            {
                return failureResult<Function>(recordFailure(), parameters...);
            }
        }
    };

    template <typename T, std::size_t... TIndexes>
    void writeStubs(FunctionBytes* const destination, std::index_sequence<TIndexes...> /*indexes*/) noexcept
    {
        ((destination[TIndexes] = encodeFunction<T>(&CallbackStub<T, TIndexes>::call)), ...);
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
