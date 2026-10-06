// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from traits.hpp.

#pragma once

#include <array>
#include <cstddef>
#include <cstring>
#include <string_view>
#include <mpcabi/detail/object_representation.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/function_traits.hpp>
#include <mpcabi/rpc/ids.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/rpc/stack.hpp>
#include <mpcabi/rpc/wire.hpp>
#include <type_traits>
#include <utility>

namespace mpcabi
{

    /// Classifies the transfer behavior associated with one C++ type.
    enum class TransferKind
    {
        Value,
        Custom,
        Handle,
        Callback
    };

    class TypeRegistry;

    /// Default IPC type traits for trivially copyable value types.
    template <typename TType>
    struct IpcTypeTraits
    {
        /// Transfer behavior for the type.
        static constexpr TransferKind Kind = TransferKind::Value;
    };

    /// Function pointers are encoded as callback/function-pair descriptors, not raw process-local addresses.
    template <typename TReturn, typename... TArgs>
    struct IpcTypeTraits<TReturn (*)(TArgs...)>
    {
        /// Transfer behavior for the type.
        static constexpr TransferKind Kind = TransferKind::Callback;
    };

    /// Noexcept function pointers are encoded as callback/function-pair descriptors.
    template <typename TReturn, typename... TArgs>
    struct IpcTypeTraits<TReturn (*)(TArgs...) noexcept>
    {
        /// Transfer behavior for the type.
        static constexpr TransferKind Kind = TransferKind::Callback;
    };

    /// Lists the IPC types initialized by a registry or connection.
    template <typename... TTypes>
    struct UseTypes
    {
    };

    /// Stores raw bytes used to preserve a function-pointer representation.
    using FunctionBytes = std::array<unsigned char, MaxFunctionPointerBytes>;

    namespace detail
    {

        /// Provides one process-local key object for a template type.
        template <typename TType>
        struct TypeKey final
        {
            /// Static key object used only for its address.
            static const unsigned char Value;
        };

        template <typename TType>
        inline const unsigned char TypeKey<TType>::Value = 0U;

        /// Returns a stable local key for a template type inside one process.
        template <typename TType>
        const void* typeKey() noexcept
        {
            return static_cast<const void*>(&TypeKey<TType>::Value);
        }

        /// Returns the compiler-provided spelling used by legacy local-only callback type ids.
        template <typename TCallback>
        constexpr std::string_view callbackTypeNameView() noexcept
        {
#if defined(_MSC_VER)
            return std::string_view{__FUNCSIG__};
#else
            return std::string_view{__PRETTY_FUNCTION__};
#endif
        }

        /// Builds the fixed-size wire name for one callback name.
        inline CallbackTypeId callbackTypeIdFromName(const char* const name)
        {
            if (name == nullptr)
            {
                throw CallbackError{"callback type name is null"};
            }
            CallbackTypeId id{};
            const std::size_t length = std::strlen(name);
            if (length >= id.size())
            {
                throw CallbackError{"callback type name is too long"};
            }
            mpcabi::detail::copyBytes(id.data(), name, length);
            return id;
        }

        /// Builds the fixed-size wire name for one callback signature.
        template <typename TCallback>
        CallbackTypeId callbackTypeId()
        {
            const std::string_view name = callbackTypeNameView<TCallback>();
            CallbackTypeId id{};
            if (name.size() >= id.size())
            {
                throw CallbackError{"callback type name is too long"};
            }
            mpcabi::detail::copyBytes(id.data(), name.data(), name.size());
            return id;
        }

        /// Detects whether an IPC trait has an init hook.
        template <typename TType, typename = void>
        struct HasInit : std::false_type
        {
        };

        /// Detects whether an IPC trait has an init hook.
        template <typename TType>
        struct HasInit<TType, std::void_t<decltype(IpcTypeTraits<TType>::init(std::declval<TypeRegistry&>()))>>
            : std::true_type
        {
        };

        /// Encodes a function pointer through the documented object-representation boundary.
        template <typename TFunction>
        FunctionBytes encodeFunctionPointer(TFunction function) noexcept
        {
            return encodeFunctionPointerBytes<TFunction, MaxFunctionPointerBytes>(function);
        }

        /// Decodes a process-local function pointer through the documented object-representation boundary.
        template <typename TFunction>
        TFunction decodeFunctionPointer(const FunctionBytes& bytes) noexcept
        {
            return decodeFunctionPointerBytes<TFunction, MaxFunctionPointerBytes>(bytes);
        }

    } // namespace detail

    /// Writes one argument using its registered transfer behavior.
    template <typename TType>
    void writeArgument(CallWriter& writer, const TType& value);

    /// Reads one argument using its registered transfer behavior.
    template <typename TType>
    TType readArgument(CallReader& reader);

    /// Dispatches a raw callback object by type-specific signature.
    using CallbackDispatchFunction = void (*)(const FunctionBytes&, SharedStack&, SharedStack&, Runtime&);

    /// Stores static callback slots and callback dispatch metadata for one type.
    struct CallbackTypeEntry final
    {
        /// Local template key for the callback type.
        const void* typeKey;

        /// Wire callback type name.
        CallbackTypeId typeId;

        /// Dispatch function for locally owned callback objects.
        CallbackDispatchFunction dispatcher;

        /// Raw registered callback slot pointers.
        std::array<FunctionBytes, MaxCallbackSlotCount> slots;

        /// Number of valid slots.
        std::size_t slotCount;

        /// True when this entry is used.
        bool active;
    };

    /// Stores callback type registrations for one endpoint.
    class TypeRegistry final
    {
      public:
        /// Creates an empty type registry.
        TypeRegistry() noexcept : entries_{}, count_{0U} {}

        /// Registers one static callback slot using a compiler-derived local callback type id.
        /// Use the overload taking an explicit name for any cross-process or cross-toolchain ABI boundary.
        template <typename TCallback>
        [[deprecated("use registerCallbackSlot(callback, explicitName) for stable callback ABI names")]]
        void registerCallbackSlot(TCallback callback)
        {
            registerCallbackSlot<TCallback>(callback, detail::callbackTypeId<TCallback>());
        }

        /// Registers one named static callback slot for a callback type.
        template <typename TCallback>
        void registerCallbackSlot(TCallback callback, const char* const name)
        {
            registerCallbackSlot<TCallback>(callback, detail::callbackTypeIdFromName(name));
        }

        /// Initializes all type traits listed by a UseTypes object.
        template <typename... TTypes>
        void initialize(UseTypes<TTypes...>)
        {
            static_cast<void>(std::initializer_list<int>{(initializeOne<TTypes>(), 0)...});
        }

        /// Registers a callback signature using a compiler-derived local callback type id.
        /// Use the overload taking an explicit name for any cross-process or cross-toolchain ABI boundary.
        template <typename TCallback>
        [[deprecated("use registerCallbackType(explicitName) for stable callback ABI names")]]
        void registerCallbackType()
        {
            ensureCallbackType<TCallback>(detail::callbackTypeId<TCallback>());
        }

        /// Registers a named callback signature without adding any local materialization slots.
        template <typename TCallback>
        void registerCallbackType(const char* const name)
        {
            ensureCallbackType<TCallback>(detail::callbackTypeIdFromName(name));
        }

        /// Returns the callback type id for a callback type.
        template <typename TCallback>
        CallbackTypeId callbackTypeId() const
        {
            const CallbackTypeEntry* const entry = findEntry(detail::typeKey<TCallback>());
            if (entry == nullptr)
            {
                throw CallbackError{"callback type is not registered"};
            }
            return entry->typeId;
        }

        /// Returns the number of registered slots for a callback type.
        template <typename TCallback>
        std::size_t callbackSlotCount() const
        {
            const CallbackTypeEntry* const entry = findEntry(detail::typeKey<TCallback>());
            return (entry == nullptr) ? 0U : entry->slotCount;
        }

        /// Returns one registered callback slot for a callback type.
        template <typename TCallback>
        TCallback callbackSlot(const std::size_t index) const
        {
            const CallbackTypeEntry* const entry = findEntry(detail::typeKey<TCallback>());
            if (entry == nullptr)
            {
                throw CallbackError{"callback type is not registered"};
            }
            if (index >= entry->slotCount)
            {
                throw CallbackError{"callback slot index out of range"};
            }
            return detail::decodeFunctionPointer<TCallback>(entry->slots[index]);
        }

        /// Returns the number of materialization slots for a callback type id.
        std::size_t callbackSlotCountById(const CallbackTypeId typeId) const
        {
            return callbackTypeById(typeId).slotCount;
        }

        /// Returns one materialization slot function pointer representation by callback type id.
        FunctionBytes callbackSlotById(const CallbackTypeId typeId, const CallbackSlotIndex slotIndex) const
        {
            const CallbackTypeEntry& entry = callbackTypeById(typeId);
            if (slotIndex >= entry.slotCount)
            {
                throw CallbackError{"callback slot index out of range"};
            }
            return entry.slots[slotIndex];
        }

        /// Returns a callback type entry by wire name.
        const CallbackTypeEntry& callbackTypeById(const CallbackTypeId typeId) const
        {
            for (std::size_t index = 0U; index < count_; ++index)
            {
                if (entries_[index].typeId == typeId)
                {
                    return entries_[index];
                }
            }
            throw CallbackError{"unknown callback type id"};
        }

      private:
        /// Initializes one type trait if it exposes an init hook.
        template <typename TType>
        void initializeOne()
        {
            initializeOneImpl<TType>(typename detail::HasInit<TType>::type{});
        }

        /// Invokes an existing init hook.
        template <typename TType>
        void initializeOneImpl(std::true_type)
        {
            IpcTypeTraits<TType>::init(*this);
        }

        /// Ignores a type with no init hook.
        template <typename TType>
        void initializeOneImpl(std::false_type) noexcept
        {
            static_cast<void>(sizeof(TType));
        }


        /// Registers one encoded callback slot into an already resolved callback type name.
        template <typename TCallback>
        void registerCallbackSlot(TCallback callback, const CallbackTypeId typeId)
        {
            static_assert(std::is_pointer<TCallback>::value, "callback slots must be function pointers");
            CallbackTypeEntry& entry = ensureCallbackType<TCallback>(typeId);
            if (entry.slotCount >= MaxCallbackSlotCount)
            {
                throw CallbackError{"too many callback slots"};
            }
            entry.slots[entry.slotCount] = detail::encodeFunctionPointer(callback);
            ++entry.slotCount;
        }

        /// Ensures that a callback type has a registry entry with the given wire name.
        template <typename TCallback>
        CallbackTypeEntry& ensureCallbackType(const CallbackTypeId typeId)
        {
            const void* const key = detail::typeKey<TCallback>();
            CallbackTypeEntry* const existing = findEntry(key);
            if (existing != nullptr)
            {
                if (existing->typeId != typeId)
                {
                    throw CallbackError{"callback type registered with different name"};
                }
                return *existing;
            }
            const CallbackTypeEntry* const existingName = findEntryById(typeId);
            if ((existingName != nullptr) && (existingName->typeKey != key))
            {
                throw CallbackError{"callback type name already registered for different signature"};
            }
            if (count_ >= MaxCallbackTypeCount)
            {
                throw CallbackError{"too many callback types"};
            }
            CallbackTypeEntry& entry = entries_[count_];
            entry.typeKey = key;
            entry.typeId = typeId;
            entry.dispatcher = &dispatchCallback<TCallback>;
            entry.slotCount = 0U;
            entry.active = true;
            ++count_;
            return entry;
        }


        /// Finds a callback entry by local template key.
        CallbackTypeEntry* findEntry(const void* const key) noexcept
        {
            for (std::size_t index = 0U; index < count_; ++index)
            {
                if (entries_[index].active && (entries_[index].typeKey == key))
                {
                    return &entries_[index];
                }
            }
            return nullptr;
        }

        /// Finds a callback entry by local template key.
        const CallbackTypeEntry* findEntry(const void* const key) const noexcept
        {
            for (std::size_t index = 0U; index < count_; ++index)
            {
                if (entries_[index].active && (entries_[index].typeKey == key))
                {
                    return &entries_[index];
                }
            }
            return nullptr;
        }

        /// Finds a callback entry by wire name.
        const CallbackTypeEntry* findEntryById(const CallbackTypeId typeId) const noexcept
        {
            for (std::size_t index = 0U; index < count_; ++index)
            {
                if (entries_[index].active && (entries_[index].typeId == typeId))
                {
                    return &entries_[index];
                }
            }
            return nullptr;
        }

        /// Dispatches a callback object for a concrete callback function-pointer type.
        template <typename TCallback>
        static void dispatchCallback(const FunctionBytes& functionBytes, SharedStack& arguments, SharedStack& result,
                                     Runtime& runtime)
        {
            using Traits = FunctionTraits<TCallback>;
            using ReturnType = typename Traits::ReturnType;
            TCallback callback = detail::decodeFunctionPointer<TCallback>(functionBytes);
            CallReader reader{arguments, &runtime};
            CallWriter writer{result, &runtime};
            invokeCallbackImpl<TCallback, ReturnType>(callback, reader, writer,
                                                      std::make_index_sequence<Traits::Arity>{});
        }

        /// Invokes a typed callback using deserialized arguments.
        template <typename TCallback, typename TReturn, std::size_t... TIndexes>
        static void invokeCallbackImpl(TCallback callback, CallReader& reader, CallWriter& writer,
                                       std::index_sequence<TIndexes...>)
        {
            using ArgsTuple = typename FunctionTraits<TCallback>::ArgsTuple;
            std::tuple<typename std::tuple_element<TIndexes, ArgsTuple>::type...> args{
                readArgument<typename std::tuple_element<TIndexes, ArgsTuple>::type>(reader)...};
            if constexpr (std::is_void<TReturn>::value)
            {
                static_cast<void>(std::apply(callback, args));
            }
            else
            {
                const TReturn value = std::apply(callback, args);
                writeArgument<TReturn>(writer, value);
            }
        }

        /// Fixed callback type table.
        std::array<CallbackTypeEntry, MaxCallbackTypeCount> entries_;

        /// Number of active callback type entries.
        std::size_t count_;
    };

    /// Writes one argument using its registered transfer behavior.
    template <typename TType>
    void writeArgument(CallWriter& writer, const TType& value)
    {
        using Traits = IpcTypeTraits<TType>;
        if constexpr (Traits::Kind == TransferKind::Value)
        {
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
        else if constexpr (Traits::Kind == TransferKind::Callback)
        {
            writer.writeCallback(value);
        }
    }

    /// Reads one argument using its registered transfer behavior.
    template <typename TType>
    TType readArgument(CallReader& reader)
    {
        using Traits = IpcTypeTraits<TType>;
        if constexpr (Traits::Kind == TransferKind::Value)
        {
            return reader.read<TType>();
        }
        else if constexpr (Traits::Kind == TransferKind::Custom)
        {
            return Traits::Adapter::readArgument(reader);
        }
        else if constexpr (Traits::Kind == TransferKind::Handle)
        {
            return reader.readHandle<TType>();
        }
        else
        {
            return reader.readCallback<TType>();
        }
    }

} // namespace mpcabi
