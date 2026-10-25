// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// How arguments and results travel: IpcTypeTraits and their transfer kinds, the CallWriter and CallReader of the
/// stacks that carry them, and the addresses of data pushed into those stacks.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <mpcabi/config.hpp>
#include <mpcabi/detail/object_representation.hpp>
#include <mpcabi/rpc/detail/call_context.hpp>
#include <mpcabi/rpc/detail/function_traits.hpp>
#include <mpcabi/rpc/detail/stack.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <type_traits>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// A copy-back registered with CallWriter::copyBackOnReturn().
    struct CopyBack final
    {
        void* destination;
        std::size_t offset;
        std::size_t byteCount;
    };

    template <typename T>
    inline constexpr bool IsFunctionPointer = std::is_pointer_v<T> && std::is_function_v<std::remove_pointer_t<T>>;

    template <typename T>
    FunctionBytes encodeFunction(const T function) noexcept
    {
        return mpcabi::detail::encodeFunctionPointerBytes<T, MaxFunctionPointerBytes>(function);
    }

    template <typename T>
    T decodeFunction(const FunctionBytes& bytes) noexcept
    {
        return mpcabi::detail::decodeFunctionPointerBytes<T, MaxFunctionPointerBytes>(bytes);
    }

    /// The context of a writer or reader that sends or receives a callback. Throws CallbackError (InvalidArgument)
    /// when there is none.
    inline const CallContext& callbackContext(const CallContext* const context)
    {
        if (context == nullptr)
        {
            throw CallbackError{LastErrorCode::InvalidArgument, "this stack carries no callbacks"};
        }
        return *context;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail

namespace mpcabi::rpc
{
    MPCABI_BEGIN_NAMESPACE

    /// How the arguments and results of a type travel (IpcTypeTraits::Kind). The values enter the signature
    /// fingerprint and never change.
    enum class TransferKind
    {
        /// The bytes of the object, copied as they are; the type must be trivially copyable. A pointer travels as its
        /// address and is never dereferenced.
        Value = 0,

        /// IpcTypeTraits<T>::Adapter moves the value with `static void writeArgument(CallWriter&, const T&)` and
        /// `static T readArgument(CallReader&)`.
        Custom = 1,

        /// A pointer that travels as a std::uintptr_t and is never dereferenced.
        Handle = 2,

        /// A function pointer: null, or a callback registered with the connection.
        Callback = 3
    };

    /// How arguments and results of type `T` travel: `Kind`, and for TransferKind::Custom an `Adapter`. Specialize it
    /// in namespace mpcabi::rpc; both peers must use the same traits. A specialization may add
    /// `static void init(TypeRegistration&)`, which runs for the types that a UseTypes lists. By default an object
    /// travels as its bytes (Value) and a function pointer as a callback (Callback).
    /// \par Trust
    /// Values arrive as the peer wrote them; mpcabi checks only its own metadata ("SECURITY.md, Trust model"). A bool
    /// is read as a byte and converted with != 0; enums and structs arrive as their bytes.
    /// \snippet test_rpc_snippets.cpp traits
    template <typename T>
    struct IpcTypeTraits
    {
        static constexpr TransferKind Kind = TransferKind::Value;
    };

    /// Function pointers travel as callbacks.
    template <typename TResult, typename... TParameters>
    struct IpcTypeTraits<TResult (*)(TParameters...)>
    {
        static constexpr TransferKind Kind = TransferKind::Callback;
    };

    /// noexcept function pointers travel as callbacks.
    template <typename TResult, typename... TParameters>
    struct IpcTypeTraits<TResult (*)(TParameters...) noexcept>
    {
        static constexpr TransferKind Kind = TransferKind::Callback;
    };

    /// The types whose IpcTypeTraits::init hooks run when a FunctionCollection is made or a Client connects.
    template <typename... T>
    struct UseTypes final
    {
    };

    /// Where a CallWriter put pushed data in the stack it writes: a byte offset and an element count. Pass it as an
    /// argument; the receiving side reads the data with CallReader::pointer(). It means something only to the request
    /// that carries the stack.
    template <typename T>
    class RemoteStackAddress final
    {
      public:
        /// No data: offset and count 0.
        constexpr RemoteStackAddress() noexcept = default;

        /// \param offset bytes from the start of the stack
        /// \param count elements of T
        constexpr RemoteStackAddress(const std::size_t offset, const std::size_t count) noexcept
            : offset_{offset}, count_{count}
        {
        }

        /// Bytes from the start of the stack.
        constexpr std::size_t offset() const noexcept
        {
            return offset_;
        }

        /// Elements of T.
        constexpr std::size_t count() const noexcept
        {
            return count_;
        }

      private:
        std::size_t offset_ = 0U;
        std::size_t count_ = 0U;
    };

    /// Writes the arguments of a call, or its result, into the stack that carries them: values in order (write), and
    /// data that an argument points to (push and the other push forms, at the high end of the stack). Custom adapters
    /// receive one; the library makes one per call.
    /// \par Thread safety
    /// Valid only inside the call or adapter that received it, on its thread.
    class CallWriter final
    {
      public:
        /// \cond
        // The library makes the writer. `stack` is kept by reference; `context` is the connection the stack travels
        // on, for callbacks, and null for a stack without callbacks.
        CallWriter(detail::SharedStack& stack, detail::CallContext* const context) noexcept
            : stack_{stack}, context_{context}, copyBacks_{}, copyBackCount_{0U}
        {
        }
        /// \endcond

        /// Appends `value` to the values of the stack, which a CallReader reads in the same order.
        /// \throws StackError (Exhausted) when the stack has no room
        template <typename T>
        void write(const T& value)
        {
            static_cast<void>(stack_.pushObject(value));
        }

        /// Copies `value` into the data of the stack.
        /// \return its address
        /// \throws StackError (Exhausted) when the stack has no room
        template <typename T>
        RemoteStackAddress<T> push(const T& value)
        {
            return pushArray(&value, 1U);
        }

        /// Copies `count` elements from `values` into the data of the stack.
        /// \param values may be null when `count` is 0
        /// \param count elements
        /// \return their address
        /// \throws StackError (InvalidArgument) for null `values` and a `count` above 0
        /// \throws StackError (Exhausted) when the stack has no room
        template <typename T>
        RemoteStackAddress<T> pushArray(const T* const values, const std::size_t count)
        {
            const auto block = stack_.pushArray(values, count);
            return RemoteStackAddress<T>{block.offset().value(), count};
        }

        /// Reserves `count` elements in the data of the stack without writing them; fill them through pointer().
        /// \return their address
        /// \throws StackError (Exhausted) when the stack has no room
        template <typename T>
        RemoteStackAddress<T> pushUninitialized(const std::size_t count)
        {
            const auto block = stack_.pushUninitializedArray<T>(count);
            return RemoteStackAddress<T>{block.offset().value(), count};
        }

        /// pushArray() of the elements of `container`, which has data() and size().
        template <typename TContainer>
        auto pushContainer(const TContainer& container)
            -> RemoteStackAddress<std::remove_const_t<typename TContainer::value_type>>
        {
            return pushArray<std::remove_const_t<typename TContainer::value_type>>(container.data(), container.size());
        }

        /// Copies the elements of [`first`, `last`) into the data of the stack. The range is read twice: once to count
        /// it, once to copy it.
        /// \return their address
        /// \throws StackError (Exhausted) when the stack has no room
        template <typename TIterator>
        auto pushRange(const TIterator& first, const TIterator& last)
            -> RemoteStackAddress<std::remove_cv_t<typename std::iterator_traits<TIterator>::value_type>>
        {
            using Value = std::remove_cv_t<typename std::iterator_traits<TIterator>::value_type>;
            static_assert(std::is_base_of_v<std::forward_iterator_tag,
                                            typename std::iterator_traits<TIterator>::iterator_category>,
                          "pushRange reads the range twice, so it needs a forward iterator");
            std::size_t count = 0U;
            for (TIterator current = first; current != last; ++current)
            {
                ++count;
            }
            const RemoteStackAddress<Value> address = pushUninitialized<Value>(count);
            std::size_t index = 0U;
            for (TIterator current = first; current != last; ++current)
            {
                // Copied as bytes: a trivially copyable type need not be assignable.
                const Value value = *current;
                stack_.writeObjectAt(detail::StackOffset{address.offset() + (index * sizeof(Value))}, value);
                ++index;
            }
            return address;
        }

        /// The pushed data at `address`, for example to fill it after pushUninitialized().
        /// \throws StackError (InvalidArgument) when `address` lies outside the data or is misaligned for T
        template <typename T>
        T* pointer(const RemoteStackAddress<T> address)
        {
            return stack_.unsafePointer<T>(detail::StackOffset{address.offset()}, address.count());
        }

        /// Once the call returns, copies the elements at `address`, as the peer left them, to `destination`.
        /// \param destination room for address.count() elements; may be null when the count is 0
        /// \param address pushed data of this stack
        /// \throws StackError (InvalidArgument) for a null `destination` and a count above 0, or an `address` outside
        /// the data
        /// \throws StackError (Exhausted) beyond 16 copy-backs
        template <typename T>
        void copyBackOnReturn(T* const destination, const RemoteStackAddress<T> address)
        {
            static_assert(std::is_trivially_copyable_v<T>, "a copy-back copies bytes, so T must be trivially copyable");
            if ((destination == nullptr) && (address.count() != 0U))
            {
                throw StackError{LastErrorCode::InvalidArgument, "the copy-back destination is null"};
            }
            static_cast<void>(pointer(address));
            if (copyBackCount_ == copyBacks_.size())
            {
                throw StackError{LastErrorCode::Exhausted, "a call registers at most 16 copy-backs"};
            }
            copyBacks_[copyBackCount_] =
                detail::CopyBack{static_cast<void*>(destination), address.offset(), sizeof(T) * address.count()};
            ++copyBackCount_;
        }

        /// Copy-backs registered since the writer was made or cleared.
        std::size_t copyBackCount() const noexcept
        {
            return copyBackCount_;
        }

        /// \cond
        // The library performs the copy-backs from `returned`, the arguments as the peer sent them back. Throws
        // StackError (InvalidArgument) when a copy-back lies outside the data of `returned`.
        void applyCopyBacks(const detail::SharedStack& returned) const
        {
            for (std::size_t index = 0U; index < copyBackCount_; ++index)
            {
                const detail::CopyBack& copy = copyBacks_[index];
                returned.copyBytesAt(detail::StackOffset{copy.offset}, copy.destination, copy.byteCount);
            }
        }
        /// \endcond

        /// Forgets the registered copy-backs.
        void clearCopyBacks() noexcept
        {
            copyBackCount_ = 0U;
        }

        /// Appends `pointer` as a std::uintptr_t (TransferKind::Handle).
        /// \throws StackError (Exhausted) when the stack has no room
        template <typename T>
        void writeHandle(const T pointer)
        {
            // NOLINTNEXTLINE(bugprone-sizeof-expression): a pointer type's size is meant
            static_assert(std::is_pointer_v<T> && (sizeof(T) == sizeof(std::uintptr_t)), "a handle is a pointer");
            std::uintptr_t value = 0U;
            mpcabi::detail::copyBytes(&value, &pointer, sizeof(value));
            write(value);
        }

        /// Appends `callback` (TransferKind::Callback).
        /// \param callback null, or a pointer that resolveCallback() resolves
        /// \throws CallbackError (InvalidArgument) when `callback` is neither
        /// \throws StackError (Exhausted) when the stack has no room
        template <typename T>
        void writeCallback(const T callback)
        {
            static_assert(detail::IsFunctionPointer<T>, "a callback is a function pointer");
            detail::CallbackArgument argument{0U, 0U};
            if (callback != nullptr)
            {
                argument = detail::callbackContext(context_).exportCallback(detail::encodeFunction(callback));
            }
            write(argument);
        }

        /// The peer's pointer that `localFunction` stands for: a callback pointer registered with the connection, or
        /// the local function paired with one at registration. Null gives null.
        /// \throws CallbackError (InvalidArgument) when `localFunction` stands for none
        template <typename T>
        [[nodiscard]] T resolveCallback(const T localFunction) const
        {
            T remoteFunction = nullptr;
            if (!tryResolveCallback(localFunction, remoteFunction))
            {
                throw CallbackError{LastErrorCode::InvalidArgument,
                                    "the callback pointer is not registered with this connection"};
            }
            return remoteFunction;
        }

        /// resolveCallback() that returns false instead of throwing, with `remoteFunction` null.
        template <typename T>
        [[nodiscard]] bool tryResolveCallback(const T localFunction, T& remoteFunction) const noexcept
        {
            static_assert(detail::IsFunctionPointer<T>, "a callback is a function pointer");
            remoteFunction = nullptr;
            if (localFunction == nullptr)
            {
                return true;
            }
            detail::FunctionBytes resolved{};
            if ((context_ == nullptr) || !context_->resolveCallback(detail::encodeFunction(localFunction), resolved))
            {
                return false;
            }
            remoteFunction = detail::decodeFunction<T>(resolved);
            return true;
        }

      private:
        detail::SharedStack& stack_;
        detail::CallContext* context_;
        std::array<detail::CopyBack, 16U> copyBacks_;
        std::size_t copyBackCount_;
    };

    /// Reads the arguments of a call, or its result, from the stack that carries them, in the order a CallWriter
    /// wrote them. Custom adapters receive one; the library makes one per call.
    /// \par Thread safety
    /// Valid only inside the call or adapter that received it, on its thread.
    /// \par Trust
    /// Reads check that they stay inside the received data, not what the values mean ("SECURITY.md, Trust model").
    class CallReader final
    {
      public:
        /// \cond
        // The library makes the reader. `stack` is kept by reference; `context` is the connection the stack came on,
        // for callbacks, and null for a stack without callbacks.
        CallReader(detail::SharedStack& stack, detail::CallContext* const context) noexcept
            : stack_{stack}, context_{context}, cursor_{0U}
        {
        }
        /// \endcond

        /// The next value. A bool is read as a byte and converted with != 0.
        /// \throws StackError (InvalidArgument) when the stack holds no further value of that size
        template <typename T>
        T read()
        {
            if constexpr (std::is_same_v<std::remove_cv_t<T>, bool>)
            {
                return static_cast<unsigned int>(read<unsigned char>()) != 0U;
            }
            else
            {
                cursor_ = (cursor_ + (alignof(T) - 1U)) & ~(alignof(T) - 1U);
                const detail::StackOffset offset{cursor_};
                cursor_ += sizeof(T); // NOLINT(bugprone-sizeof-expression): a pointer type's size is meant
                return stack_.readObjectAt<T>(offset);
            }
        }

        /// The data the peer pushed at `address`. It lies in the received stack: a server function may change it, and
        /// a copy-back carries the change to the caller.
        /// \throws StackError (InvalidArgument) when `address` lies outside the data or is misaligned for T
        template <typename T>
        T* pointer(const RemoteStackAddress<T> address)
        {
            return stack_.unsafePointer<T>(detail::StackOffset{address.offset()}, address.count());
        }

        /// pointer() for reading only.
        template <typename T>
        const T* pointer(const RemoteStackAddress<T> address) const
        {
            return stack_.unsafePointer<T>(detail::StackOffset{address.offset()}, address.count());
        }

        /// The next value, as CallWriter::writeHandle() wrote it.
        /// \throws StackError (InvalidArgument) when the stack holds no further value
        template <typename T>
        T readHandle()
        {
            // NOLINTNEXTLINE(bugprone-sizeof-expression): a pointer type's size is meant
            static_assert(std::is_pointer_v<T> && (sizeof(T) == sizeof(std::uintptr_t)), "a handle is a pointer");
            const auto value = read<std::uintptr_t>();
            T pointer{};
            mpcabi::detail::copyBytes(&pointer, &value, sizeof(value));
            return pointer;
        }

        /// The next value, as CallWriter::writeCallback() wrote it: null, or the callback pointer of this process that
        /// it stands for.
        /// \throws CallbackError when it stands for none
        /// \throws StackError (InvalidArgument) when the stack holds no further value
        template <typename T>
        T readCallback()
        {
            static_assert(detail::IsFunctionPointer<T>, "a callback is a function pointer");
            const auto argument = read<detail::CallbackArgument>();
            if ((argument.typeId == 0U) && (argument.objectId == 0U))
            {
                return nullptr;
            }
            return detail::decodeFunction<T>(
                detail::callbackContext(context_).importCallback(argument, &detail::TypeKey<T>::object));
        }

      private:
        detail::SharedStack& stack_;
        detail::CallContext* context_;
        std::size_t cursor_;
    };

    /// Writes `value` the way IpcTypeTraits<T>::Kind says.
    /// \throws StackError (Exhausted) when the stack has no room, CallbackError for a callback the connection cannot
    /// send, and what a Custom adapter throws
    template <typename T>
    void writeArgument(CallWriter& writer, const T& value)
    {
        using Traits = IpcTypeTraits<T>;
        if constexpr (Traits::Kind == TransferKind::Value)
        {
            static_assert(std::is_trivially_copyable_v<T>,
                          "TransferKind::Value copies bytes; specialize IpcTypeTraits for a type that is not trivially "
                          "copyable");
            writer.write(value);
        }
        else if constexpr (Traits::Kind == TransferKind::Custom)
        {
            Traits::Adapter::writeArgument(writer, value);
        }
        else if constexpr (Traits::Kind == TransferKind::Handle)
        {
            writer.writeHandle(value);
        }
        else
        {
            static_assert(Traits::Kind == TransferKind::Callback, "unknown TransferKind");
            writer.writeCallback(value);
        }
    }

    /// Reads a `T` the way IpcTypeTraits<T>::Kind says.
    /// \throws StackError (InvalidArgument) when the stack holds no further value, CallbackError for a callback that
    /// stands for none, and what a Custom adapter throws
    template <typename T>
    T readArgument(CallReader& reader)
    {
        using Traits = IpcTypeTraits<T>;
        if constexpr (Traits::Kind == TransferKind::Value)
        {
            static_assert(std::is_trivially_copyable_v<T>,
                          "TransferKind::Value copies bytes; specialize IpcTypeTraits for a type that is not trivially "
                          "copyable");
            return reader.read<T>();
        }
        else if constexpr (Traits::Kind == TransferKind::Custom)
        {
            return Traits::Adapter::readArgument(reader);
        }
        else if constexpr (Traits::Kind == TransferKind::Handle)
        {
            return reader.readHandle<T>();
        }
        else
        {
            static_assert(Traits::Kind == TransferKind::Callback, "unknown TransferKind");
            return reader.readCallback<T>();
        }
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc
