// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from callback.hpp.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/detail/object_representation.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/function_traits.hpp>
#include <mpcabi/rpc/ids.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <mpcabi/rpc/wire.hpp>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>

namespace mpcabi
{

    class Remote;
    class Runtime;
    class SharedStack;

    /// Classifies a pointer value observed while handling a remote callback.
    enum class PointerLocation
    {
        Null,
        SharedStackCopy,
        SharedHeap,
        Local,
        Remote,
        Ambiguous,
        Invalid
    };

    /// Describes what mpcabi can prove about one pointer value.
    struct PointerInfo final
    {
        PointerLocation location;
        const void* address;
        std::size_t knownBytes;
        bool readableHere;
        bool writableHere;
        bool readableRemote;
        bool writableRemote;
    };

    /// Lightweight immutable byte view returned by pointer-resolution helpers.
    struct ByteView final
    {
        const unsigned char* data;
        std::size_t size;
    };

    /// Per-callback invocation helper used to resolve pointer arguments safely.
    class CallbackCall final
    {
      public:
        CallbackCall(Runtime& runtime, SharedStack& arguments, const CallbackPointerCopy* const pointerCopies,
                     const std::size_t pointerCopyCount) noexcept
            : arguments_{&arguments}, pointerCopies_{pointerCopies},
              pointerCopyCount_{(pointerCopyCount <= MaxCallbackPointerCopyCount) ? pointerCopyCount
                                                                                  : MaxCallbackPointerCopyCount}
        {
            static_cast<void>(runtime);
        }

        /// Returns metadata for one pointer value.
        PointerInfo pointerInfo(const void* const pointer) const noexcept
        {
            if (pointer == nullptr)
            {
                return PointerInfo{PointerLocation::Null, pointer, 0U, true, false, true, false};
            }
            const CallbackPointerCopy* const copied = findCopy(pointer);
            if (copied != nullptr)
            {
                return PointerInfo{
                    PointerLocation::SharedStackCopy, pointer, copied->byteCount, true, true, true, false};
            }
            return PointerInfo{PointerLocation::Local, pointer, 0U, true, true, false, false};
        }

        /// Returns true when the pointer was copied from the callback-calling process into this call stack.
        bool isRemoteCopyAvailable(const void* const pointer) const noexcept
        {
            return findCopy(pointer) != nullptr;
        }

        /// Returns true when a heap object reports that this pointer belongs to its fixed shared address range.
        template <typename THeap>
        bool isSharedHeap(const THeap& heap, const void* const pointer) const noexcept
        {
            return heap.heap().contains(pointer);
        }

        /// Non-throwing form of resolveNullTerminated(). Returns nullptr when stack metadata is invalid.
        const char* tryResolveNullTerminated(const char* const text) const noexcept
        {
            try
            {
                if (text == nullptr)
                {
                    return nullptr;
                }
                const CallbackPointerCopy* const copied = findCopy(text);
                if (copied != nullptr)
                {
                    return copiedPointer<char>(*copied, copied->byteCount);
                }
                return text;
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                return nullptr;
            }
        }

        /// Returns a pointer to a null-terminated string usable in this process.
        const char* resolveNullTerminated(const char* const text) const
        {
            const char* const resolved = tryResolveNullTerminated(text);
            if ((text != nullptr) && (resolved == nullptr))
            {
                throw CallbackError{"failed to resolve null-terminated pointer"};
            }
            return resolved;
        }

        /// Non-throwing form of copyNullTerminatedFromRemote().
        bool tryCopyNullTerminatedFromRemote(const char* const text, const char*& resolved) const noexcept
        {
            try
            {
                const CallbackPointerCopy* const copied = findCopy(text);
                if (copied == nullptr)
                {
                    resolved = nullptr;
                    return false;
                }
                resolved = copiedPointer<char>(*copied, copied->byteCount);
                return true;
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                resolved = nullptr;
                return false;
            }
        }

        /// Returns a pointer to a null-terminated string copied from the callback-calling process.
        const char* copyNullTerminatedFromRemote(const char* const text) const
        {
            const char* resolved = nullptr;
            if (!tryCopyNullTerminatedFromRemote(text, resolved))
            {
                throw CallbackError{"no remote null-terminated copy is available for pointer"};
            }
            return resolved;
        }

        /// Non-throwing form of copyBufferFromRemote().
        bool tryCopyBufferFromRemote(const void* const pointer, const std::size_t byteCount, ByteView& view) const noexcept
        {
            try
            {
                const CallbackPointerCopy* const copied = findCopy(pointer);
                if ((copied == nullptr) || (byteCount > copied->byteCount))
                {
                    view = ByteView{nullptr, 0U};
                    return false;
                }
                view = ByteView{copiedPointer<unsigned char>(*copied, byteCount), byteCount};
                return true;
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                view = ByteView{nullptr, 0U};
                return false;
            }
        }

        /// Returns bytes copied from the callback-calling process.
        ByteView copyBufferFromRemote(const void* const pointer, const std::size_t byteCount) const
        {
            ByteView view{};
            if (!tryCopyBufferFromRemote(pointer, byteCount, view))
            {
                throw CallbackError{"no remote buffer copy is available for pointer"};
            }
            return view;
        }

        /// Non-throwing form of resolveBuffer().
        bool tryResolveBuffer(const void* const pointer, const std::size_t byteCount, ByteView& view) const noexcept
        {
            try
            {
                const CallbackPointerCopy* const copied = findCopy(pointer);
                if (copied != nullptr)
                {
                    if (byteCount > copied->byteCount)
                    {
                        view = ByteView{nullptr, 0U};
                        return false;
                    }
                    view = ByteView{copiedPointer<unsigned char>(*copied, byteCount), byteCount};
                    return true;
                }
                view = ByteView{static_cast<const unsigned char*>(pointer), byteCount};
                return true;
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                view = ByteView{nullptr, 0U};
                return false;
            }
        }

        /// Returns a local byte view. Shared-stack copies are automatic and scoped to the callback invocation.
        ///
        /// \warning If no attached remote copy exists, this intentionally falls back to the raw pointer value. That is
        /// safe only when the pointer is known to refer to memory valid in this process (for example, a fixed-address
        /// shared-heap mapping or a same-process callback). Never use this fallback for an untrusted peer-supplied
        /// pointer. Use copyBufferFromRemote()/tryCopyBufferFromRemote() when remote-copy-only semantics are required.
        ByteView resolveBuffer(const void* const pointer, const std::size_t byteCount) const
        {
            ByteView view{};
            if (!tryResolveBuffer(pointer, byteCount, view))
            {
                throw CallbackError{"failed to resolve callback buffer"};
            }
            return view;
        }

      private:
        const CallbackPointerCopy* findCopy(const void* const pointer) const noexcept
        {
            const std::uintptr_t address = detail::addressFromPointer(pointer);
            for (std::size_t index = 0U; index < pointerCopyCount_; ++index)
            {
                if (pointerCopies_[index].remoteAddress == address)
                {
                    return &pointerCopies_[index];
                }
            }
            return nullptr;
        }

        template <typename TType>
        TType* copiedPointer(const CallbackPointerCopy& copied, const std::size_t count) const
        {
            return arguments_->pointer<TType>(StackOffset{copied.stackOffset}, count);
        }

        SharedStack* arguments_;
        const CallbackPointerCopy* pointerCopies_;
        std::size_t pointerCopyCount_;
    };

    /// Default callback failure policy. Non-void callbacks return value-initialized data on failure.
    template <typename TCallback>
    struct CallbackPolicy
    {
        static typename FunctionTraits<TCallback>::ReturnType onFailure(const char* const message) noexcept
        {
            detail::setLastError(detail::LastErrorCode::RuntimeError, message);
            using ReturnType = typename FunctionTraits<TCallback>::ReturnType;
            if constexpr (std::is_void<ReturnType>::value)
            {
                return;
            }
            else
            {
                return ReturnType{};
            }
        }
    };

    /// Static callback stub instantiated in the callback-using process.
    template <typename TCallback, std::size_t TSlot>
    struct CallbackStub;

    template <typename TReturn, typename... TArgs, std::size_t TSlot>
    struct CallbackStub<TReturn (*)(TArgs...), TSlot> final
    {
        static TReturn call(TArgs... args) noexcept;
    };

    template <typename TReturn, typename... TArgs, std::size_t TSlot>
    struct CallbackStub<TReturn (*)(TArgs...) noexcept, TSlot> final
    {
        static TReturn call(TArgs... args) noexcept;
    };

    /// Declares the server-side stub capacity for one callback signature.
    template <typename TCallback, std::size_t TCount>
    class CallbackStubSet final
    {
      public:
        explicit CallbackStubSet(const char* const name) noexcept : name_{name}
        {
            static_assert(std::is_pointer<TCallback>::value, "callback signatures must be function pointer types");
            static_assert(TCount <= MaxCallbackSlotCount, "callback stub count exceeds MaxCallbackSlotCount");
        }

        void registerInto(TypeRegistry& registry) const
        {
            registry.registerCallbackType<TCallback>(name_);
            registerSlots(registry, std::make_index_sequence<TCount>{});
        }

      private:
        template <std::size_t... TIndexes>
        void registerSlots(TypeRegistry& registry, std::index_sequence<TIndexes...>) const
        {
            static_cast<void>(std::initializer_list<int>{
                (registry.registerCallbackSlot<TCallback>(&CallbackStub<TCallback, TIndexes>::call, name_), 0)...});
        }

        const char* name_;
    };

    /// Owns the callback stub signatures supported by a server runtime.
    class CallbackStubs final
    {
      public:
        CallbackStubs() noexcept : registry_{} {}

        template <typename... TSets>
        explicit CallbackStubs(const TSets&... sets) : registry_{}
        {
            static_cast<void>(std::initializer_list<int>{(sets.registerInto(registry_), 0)...});
        }

        const TypeRegistry& registry() const noexcept
        {
            return registry_;
        }

      private:
        TypeRegistry registry_;
    };

    /// Stores one inbound callback slot binding.
    struct CallbackBinding final
    {
        CallbackTypeId typeId;
        CallbackSlotIndex slotIndex;
        ConversationId conversationId;
        FrameId ownerFrameId;
        LogicalThreadId ownerThreadId;
        CallbackObjectId callbackObjectId;
        bool active;
    };

    using CallbackObjectDispatch = void (*)(void*, SharedStack&, SharedStack&, Runtime&, const CallbackPointerCopy*,
                                            std::size_t) noexcept;
    using CallbackObjectDestroy = void (*)(void*) noexcept;

    /// Stores one locally exported callback object.
    struct CallbackObject final
    {
        CallbackTypeId typeId;
        CallbackObjectId objectId;
        void* handler;
        CallbackObjectDispatch dispatch;
        CallbackObjectDestroy destroy;
        std::uint32_t dispatchCount;
        bool releasePending;
        bool active;
    };

    /// Stores active inbound callback bindings and local exported callback objects.
    class CallbackStore final
    {
      public:
        CallbackStore() noexcept : bindings_{}, objects_{}, nextObjectId_{1U} {}

        ~CallbackStore() noexcept
        {
            for (CallbackObject& object : objects_)
            {
                releaseObject(object.typeId, object.objectId);
            }
        }

        template <typename TCallback, typename THandler>
        CallbackObjectId exportHandler(const CallbackTypeId typeId, THandler&& handler)
        {
            using HandlerType = typename std::decay<THandler>::type;
            CallbackObject& object = freeObject();
            object.typeId = typeId;
            object.objectId = nextObjectId_;
            object.handler = new HandlerType{std::forward<THandler>(handler)};
            object.dispatch = &dispatchHandler<TCallback, HandlerType>;
            object.destroy = &destroyHandler<HandlerType>;
            object.dispatchCount = 0U;
            object.releasePending = false;
            object.active = true;
            ++nextObjectId_;
            return object.objectId;
        }

        CallbackObject acquireObject(const CallbackTypeId typeId, const CallbackObjectId objectId)
        {
            for (CallbackObject& object : objects_)
            {
                if (object.active && (object.typeId == typeId) && (object.objectId == objectId))
                {
                    ++object.dispatchCount;
                    return object;
                }
            }
            throw CallbackError{"callback object not found"};
        }

        void releaseObject(const CallbackTypeId typeId, const CallbackObjectId objectId) noexcept
        {
            if (objectId == NoCallbackObject)
            {
                return;
            }
            for (CallbackObject& object : objects_)
            {
                if (object.active && (object.typeId == typeId) && (object.objectId == objectId))
                {
                    object.active = false;
                    if (object.dispatchCount > 0U)
                    {
                        object.releasePending = true;
                    }
                    else
                    {
                        destroyObject(object);
                    }
                    return;
                }
            }
        }

        void releaseObjectInvocation(const CallbackTypeId typeId, const CallbackObjectId objectId) noexcept
        {
            for (CallbackObject& object : objects_)
            {
                if ((object.typeId == typeId) && (object.objectId == objectId) && (object.dispatchCount > 0U))
                {
                    --object.dispatchCount;
                    if ((object.dispatchCount == 0U) && object.releasePending)
                    {
                        destroyObject(object);
                    }
                    return;
                }
            }
        }

        CallbackSlotIndex bindSlot(const CallbackTypeId typeId, const std::size_t slotCount,
                                   const ConversationId conversationId, const FrameId ownerFrameId,
                                   const LogicalThreadId ownerThreadId, const CallbackObjectId callbackObjectId)
        {
            for (std::size_t slot = 0U; slot < slotCount; ++slot)
            {
                if (!isSlotActive(typeId, static_cast<CallbackSlotIndex>(slot)))
                {
                    CallbackBinding& binding = freeBinding();
                    binding.typeId = typeId;
                    binding.slotIndex = static_cast<CallbackSlotIndex>(slot);
                    binding.conversationId = conversationId;
                    binding.ownerFrameId = ownerFrameId;
                    binding.ownerThreadId = ownerThreadId;
                    binding.callbackObjectId = callbackObjectId;
                    binding.active = true;
                    return binding.slotIndex;
                }
            }
            throw CallbackError{"callback stub capacity exhausted"};
        }

        const CallbackBinding& resolveSlot(const CallbackTypeId typeId, const CallbackSlotIndex slotIndex) const
        {
            for (const CallbackBinding& binding : bindings_)
            {
                if (binding.active && (binding.typeId == typeId) && (binding.slotIndex == slotIndex))
                {
                    return binding;
                }
            }
            throw CallbackError{"callback slot is not bound"};
        }

        bool findSlotForObject(const CallbackTypeId typeId, const CallbackObjectId objectId,
                               CallbackSlotIndex& slotIndex) const noexcept
        {
            for (const CallbackBinding& binding : bindings_)
            {
                if (binding.active && (binding.typeId == typeId) && (binding.callbackObjectId == objectId))
                {
                    slotIndex = binding.slotIndex;
                    return true;
                }
            }
            return false;
        }

        void releaseSlot(const CallbackTypeId typeId, const CallbackSlotIndex slotIndex) noexcept
        {
            for (CallbackBinding& binding : bindings_)
            {
                if (binding.active && (binding.typeId == typeId) && (binding.slotIndex == slotIndex))
                {
                    binding.active = false;
                }
            }
        }

      private:
        CallbackObject& freeObject()
        {
            for (CallbackObject& object : objects_)
            {
                if (!object.active && !object.releasePending && (object.dispatchCount == 0U))
                {
                    return object;
                }
            }
            throw CallbackError{"too many exported callback objects"};
        }

        bool isSlotActive(const CallbackTypeId typeId, const CallbackSlotIndex slotIndex) const noexcept
        {
            for (const CallbackBinding& binding : bindings_)
            {
                if (binding.active && (binding.typeId == typeId) && (binding.slotIndex == slotIndex))
                {
                    return true;
                }
            }
            return false;
        }

        CallbackBinding& freeBinding()
        {
            for (CallbackBinding& binding : bindings_)
            {
                if (!binding.active)
                {
                    return binding;
                }
            }
            throw CallbackError{"too many callback bindings"};
        }

        static void destroyObject(CallbackObject& object) noexcept
        {
            if ((object.destroy != nullptr) && (object.handler != nullptr))
            {
                object.destroy(object.handler);
            }
            object.handler = nullptr;
            object.dispatch = nullptr;
            object.destroy = nullptr;
            object.dispatchCount = 0U;
            object.releasePending = false;
            object.active = false;
        }

        template <typename THandler>
        static void destroyHandler(void* const handler) noexcept
        {
            delete static_cast<THandler*>(handler);
        }

        template <typename TCallback, typename THandler>
        static void dispatchHandler(void* const rawHandler, SharedStack& arguments, SharedStack& result,
                                    Runtime& runtime, const CallbackPointerCopy* const pointerCopies,
                                    const std::size_t pointerCopyCount) noexcept
        {
            using Traits = FunctionTraits<TCallback>;
            using ReturnType = typename Traits::ReturnType;
            auto* const handler = static_cast<THandler*>(rawHandler);
            try
            {
                CallbackCall call{runtime, arguments, pointerCopies, pointerCopyCount};
                CallReader reader{arguments, &runtime};
                CallWriter writer{result, &runtime};
                dispatchHandlerImpl<TCallback, ReturnType>(*handler, call, reader, writer,
                                                           std::make_index_sequence<Traits::Arity>{});
            }
            catch (const std::exception& exception)
            {
                detail::setLastError(detail::LastErrorCode::RuntimeError, exception.what());
                writeFailureReturn<ReturnType>(result, runtime);
            }
            catch (...)
            {
                detail::setLastError(detail::LastErrorCode::RuntimeError, "unknown callback handler failure");
                writeFailureReturn<ReturnType>(result, runtime);
            }
        }

        template <typename TCallback, typename TReturn, typename THandler, std::size_t... TIndexes>
        static void dispatchHandlerImpl(THandler& handler, CallbackCall& call, CallReader& reader, CallWriter& writer,
                                        std::index_sequence<TIndexes...>)
        {
            using ArgsTuple = typename FunctionTraits<TCallback>::ArgsTuple;
            std::tuple<typename std::tuple_element<TIndexes, ArgsTuple>::type...> args{
                readArgument<typename std::tuple_element<TIndexes, ArgsTuple>::type>(reader)...};
            if constexpr (std::is_void<TReturn>::value)
            {
                static_cast<void>(std::apply([&handler, &call](auto&&... unpacked)
                                             { handler(call, std::forward<decltype(unpacked)>(unpacked)...); }, args));
            }
            else
            {
                const TReturn value =
                    std::apply([&handler, &call](auto&&... unpacked)
                               { return handler(call, std::forward<decltype(unpacked)>(unpacked)...); }, args);
                writeArgument<TReturn>(writer, value);
            }
        }

        template <typename TReturn>
        static void writeFailureReturn(SharedStack& result, Runtime& runtime) noexcept
        {
            if constexpr (std::is_void<TReturn>::value)
            {
                static_cast<void>(result.capacity());
            }
            else
            {
                try
                {
                    CallWriter writer{result, &runtime};
                    writeArgument<TReturn>(writer, TReturn{});
                }
                catch (...) // NOLINT(bugprone-empty-catch)
                {
                }
            }
        }

        std::array<CallbackBinding, MaxCallbackBindingCount> bindings_;
        std::array<CallbackObject, MaxCallbackObjectCount> objects_;
        CallbackObjectId nextObjectId_;
    };

    /// RAII guard for a materialized remote callback pointer.
    template <typename TCallback>
    class RemoteCallbackGuard final
    {
      public:
        RemoteCallbackGuard() noexcept : remote_{nullptr}, pointer_{} {}

        RemoteCallbackGuard(Remote& remote, TCallback pointer) noexcept : remote_{&remote}, pointer_{pointer} {}

        ~RemoteCallbackGuard() noexcept
        {
            reset();
        }

        RemoteCallbackGuard(const RemoteCallbackGuard&) = delete;
        RemoteCallbackGuard& operator=(const RemoteCallbackGuard&) = delete;

        RemoteCallbackGuard(RemoteCallbackGuard&& other) noexcept : remote_{other.remote_}, pointer_{other.pointer_}
        {
            other.remote_ = nullptr;
            other.pointer_ = nullptr;
        }

        RemoteCallbackGuard& operator=(RemoteCallbackGuard&& other) noexcept
        {
            if (this != &other)
            {
                reset();
                remote_ = other.remote_;
                pointer_ = other.pointer_;
                other.remote_ = nullptr;
                other.pointer_ = nullptr;
            }
            return *this;
        }

        TCallback get() const noexcept
        {
            return pointer_;
        }

        TCallback remotePointer() const noexcept
        {
            return pointer_;
        }

        TCallback operator*() const noexcept
        {
            return pointer_;
        }

        void reset() noexcept;

      private:
        Remote* remote_;
        TCallback pointer_;
    };

} // namespace mpcabi
