// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from stack.hpp.

#pragma once

#include <array>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <mpcabi/detail/object_representation.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <type_traits>

namespace mpcabi
{

    /// Describes an offset inside an RPC stack.
    class StackOffset final
    {
      public:
        /// Creates a zero offset.
        constexpr StackOffset() noexcept : value_{0U} {}

        /// Creates an offset with an explicit byte value.
        explicit constexpr StackOffset(const std::size_t value) noexcept : value_{value} {}

        /// Returns the byte value of this offset.
        constexpr std::size_t value() const noexcept
        {
            return value_;
        }

      private:
        /// Byte offset from the beginning of the stack.
        std::size_t value_;
    };

    /// Describes a typed address inside a remote call stack.
    template <typename TType>
    class RemoteStackAddress final
    {
      public:
        /// Creates a null stack address.
        constexpr RemoteStackAddress() noexcept : offset_{}, count_{0U} {}

        /// Creates a stack address from an offset and element count.
        constexpr RemoteStackAddress(const StackOffset offset, const std::size_t count) noexcept
            : offset_{offset}, count_{count}
        {
        }

        /// Returns the byte offset inside the remote stack.
        constexpr StackOffset offset() const noexcept
        {
            return offset_;
        }

        /// Returns the number of typed elements stored at this address.
        constexpr std::size_t count() const noexcept
        {
            return count_;
        }

      private:
        /// Byte offset inside the call stack.
        StackOffset offset_;

        /// Number of elements.
        std::size_t count_;
    };

    /// Describes one allocated block inside an RPC stack.
    class StackBlock final
    {
      public:
        /// Creates an empty block.
        constexpr StackBlock() noexcept : offset_{}, size_{0U} {}

        /// Creates a block with an offset and size.
        constexpr StackBlock(const StackOffset offset, const std::size_t size) noexcept : offset_{offset}, size_{size}
        {
        }

        /// Returns the block offset.
        constexpr StackOffset offset() const noexcept
        {
            return offset_;
        }

        /// Returns the block size in bytes.
        constexpr std::size_t size() const noexcept
        {
            return size_;
        }

      private:
        /// Offset of the block in the stack.
        StackOffset offset_;

        /// Size of the block in bytes.
        std::size_t size_;
    };

    /// Stores one fixed-capacity byte stack used by a request or response frame.
    class SharedStack final
    {
      public:
        /// Creates an empty stack with the requested logical capacity.
        explicit SharedStack(const std::size_t capacity = MaxStackBytes)
            : storage_{}, top_{0U}, bottom_{capacity}, capacity_{capacity}
        {
            if (capacity_ > MaxStackBytes)
            {
                throw StackError{"stack capacity exceeds MaxStackBytes"};
            }
            storage_ = std::make_unique<Storage>();
        }

        /// Deep-copies one stack without placing the bounded payload buffer on the native thread stack.
        SharedStack(const SharedStack& other)
            : storage_{std::make_unique<Storage>(*other.storage_)}, top_{other.top_}, bottom_{other.bottom_},
              capacity_{other.capacity_}
        {
        }

        /// Deep-copies one stack while retaining independent backing storage.
        SharedStack& operator=(const SharedStack& other)
        {
            if (this != &other)
            {
                auto replacement = std::make_unique<Storage>(*other.storage_);
                storage_ = std::move(replacement);
                top_ = other.top_;
                bottom_ = other.bottom_;
                capacity_ = other.capacity_;
            }
            return *this;
        }


        /// Captures stack allocation metadata for scoped restore.
        struct Checkpoint final
        {
            /// Current metadata top offset in bytes.
            std::size_t top;

            /// Current array/data bottom offset in bytes.
            std::size_t bottom;
        };

        /// Returns the current stack allocation checkpoint.
        Checkpoint checkpoint() const noexcept
        {
            return Checkpoint{top_, bottom_};
        }

        /// Restores the stack allocation metadata to a previous checkpoint.
        void restore(const Checkpoint checkpoint) noexcept
        {
            top_ = checkpoint.top;
            bottom_ = checkpoint.bottom;
        }

        /// Clears all allocations from the stack.
        void clear() noexcept
        {
            top_ = 0U;
            bottom_ = capacity_;
        }

        /// Returns the configured logical capacity in bytes.
        std::size_t capacity() const noexcept
        {
            return capacity_;
        }

        /// Returns the number of bytes currently occupied by low-end metadata and high-end data extents.
        std::size_t used() const noexcept
        {
            return top_ + (capacity_ - bottom_);
        }

        /// Returns the low-end byte extent used by scalar metadata.
        std::size_t topBytes() const noexcept
        {
            return top_;
        }

        /// Returns the offset of the high-end byte extent used by stack array data.
        std::size_t bottomOffset() const noexcept
        {
            return bottom_;
        }

        /// Sets a contiguous low-end used byte count after external payload loading.
        void setUsed(const std::size_t used)
        {
            setExtents(used, capacity_);
        }

        /// Sets explicit low-end and high-end extents after external payload loading.
        void setExtents(const std::size_t topBytes, const std::size_t bottomOffset)
        {
            if ((topBytes > capacity_) || (bottomOffset > capacity_) || (topBytes > bottomOffset))
            {
                throw StackError{"stack used extents are invalid"};
            }
            top_ = topBytes;
            bottom_ = bottomOffset;
        }

        /// Returns a mutable byte pointer to the stack storage.
        unsigned char* data() noexcept
        {
            return storage_->bytes.data();
        }

        /// Returns an immutable byte pointer to the stack storage.
        const unsigned char* data() const noexcept
        {
            return storage_->bytes.data();
        }

        /// Pushes one trivially copyable object and returns its stack block.
        template <typename TType>
        StackBlock pushObject(const TType& value)
        {
            static_assert(std::is_trivially_copyable<TType>::value, "stack objects must be trivially copyable");
            static_assert(alignof(TType) <= MaxStackAlignment, "stack object alignment exceeds MaxStackAlignment");
            const std::size_t offset = allocate(sizeof(TType), alignof(TType));
            mpcabi::detail::copyBytes(&storage_->bytes[offset], static_cast<const void*>(&value),
                                      sizeof(TType)); // NOLINT(bugprone-multi-level-implicit-pointer-conversion)
            return StackBlock{StackOffset{offset}, sizeof(TType)};
        }

        /// Pushes one trivially copyable object and returns its typed remote stack address.
        template <typename TType>
        RemoteStackAddress<TType> pushObjectAddress(const TType& value)
        {
            const StackBlock block = pushObject(value);
            return RemoteStackAddress<TType>{block.offset(), 1U};
        }

        /// Pushes an array of trivially copyable objects and returns its stack block.
        template <typename TType>
        StackBlock pushArray(const TType* const values, const std::size_t count)
        {
            static_assert(std::is_trivially_copyable<TType>::value, "stack arrays must be trivially copyable");
            static_assert(alignof(TType) <= MaxStackAlignment, "stack array alignment exceeds MaxStackAlignment");
            if ((values == nullptr) && (count > 0U))
            {
                throw StackError{"stack array source is null"};
            }
            const StackBlock block = pushUninitializedArray<TType>(count);
            if ((values != nullptr) && (block.size() > 0U))
            {
                mpcabi::detail::copyBytes(storage_->bytes.data() + block.offset().value(), values, block.size());
            }
            return block;
        }

        /// Allocates an uninitialized array block for low-level writers that fill it immediately.
        template <typename TType>
        StackBlock pushUninitializedArray(const std::size_t count)
        {
            static_assert(std::is_trivially_copyable<TType>::value, "stack arrays must be trivially copyable");
            static_assert(alignof(TType) <= MaxStackAlignment, "stack array alignment exceeds MaxStackAlignment");
            const std::size_t bytes = checkedMultiply(sizeof(TType), count);
            const std::size_t offset = allocateArray(bytes, alignof(TType));
            return StackBlock{StackOffset{offset}, bytes};
        }

        /// Pushes an array and returns its typed remote stack address.
        template <typename TType>
        RemoteStackAddress<TType> pushArrayAddress(const TType* const values, const std::size_t count)
        {
            const StackBlock block = pushArray(values, count);
            return RemoteStackAddress<TType>{block.offset(), count};
        }

        /// Reads a trivially copyable object from an explicit offset.
        template <typename TType>
        TType readObjectAt(const StackOffset offset) const
        {
            static_assert(std::is_trivially_copyable<TType>::value, "stack objects must be trivially copyable");
            static_assert(alignof(TType) <= MaxStackAlignment, "stack object alignment exceeds MaxStackAlignment");
            checkRange(offset.value(), sizeof(TType));
            struct ObjectBytes final
            {
                unsigned char data[sizeof(TType)];
            };
            ObjectBytes bytes{};
            mpcabi::detail::copyBytes(bytes.data, storage_->bytes.data() + offset.value(), sizeof(TType));
#if defined(_MSC_VER)
// VS 2022 implements the same compiler intrinsic used by the Microsoft STL's std::bit_cast.
#define MPCABI_DETAIL_HAS_BUILTIN_BIT_CAST 1
#elif defined(__has_builtin)
#if __has_builtin(__builtin_bit_cast)
#define MPCABI_DETAIL_HAS_BUILTIN_BIT_CAST 1
#endif
#endif
#if defined(MPCABI_DETAIL_HAS_BUILTIN_BIT_CAST)
            const TType value = __builtin_bit_cast(TType, bytes);
#undef MPCABI_DETAIL_HAS_BUILTIN_BIT_CAST
            return value;
#else
            static_assert(std::is_default_constructible<TType>::value,
                          "C++17 stack deserialization without compiler bit-cast support requires a default-constructible wire type");
            TType value{};
            mpcabi::detail::copyBytes(static_cast<void*>(&value), bytes.data,
                                      sizeof(TType)); // NOLINT(bugprone-multi-level-implicit-pointer-conversion)
            return value;
#endif
        }

        /// Writes a trivially copyable object to an already allocated stack offset.
        template <typename TType>
        void writeObjectAt(const StackOffset offset, const TType& value)
        {
            static_assert(std::is_trivially_copyable<TType>::value, "stack objects must be trivially copyable");
            static_assert(alignof(TType) <= MaxStackAlignment, "stack object alignment exceeds MaxStackAlignment");
            checkAligned(offset.value(), alignof(TType));
            checkRange(offset.value(), sizeof(TType));
            mpcabi::detail::copyBytes(&storage_->bytes[offset.value()], static_cast<const void*>(&value),
                                      sizeof(TType)); // NOLINT(bugprone-multi-level-implicit-pointer-conversion)
        }

        /// Copies bytes from an already allocated stack range.
        void copyBytesAt(const StackOffset offset, void* const destination, const std::size_t byteCount) const
        {
            checkRange(offset.value(), byteCount);
            if (byteCount > 0U)
            {
                mpcabi::detail::copyBytes(destination, storage_->bytes.data() + offset.value(), byteCount);
            }
        }

        /// Returns a mutable typed pointer into byte-backed stack storage for explicit low-level APIs.
        template <typename TType>
        TType* unsafePointer(const StackOffset offset, const std::size_t count)
        {
            static_assert(alignof(TType) <= MaxStackAlignment, "stack pointer alignment exceeds MaxStackAlignment");
            checkRange(offset.value(), checkedMultiply(sizeof(TType), count));
            checkAligned(offset.value(), alignof(TType));
            void* const raw = static_cast<void*>(storage_->bytes.data() + offset.value());
            return static_cast<TType*>(raw);
        }

        /// Returns an immutable typed pointer into byte-backed stack storage for explicit low-level APIs.
        template <typename TType>
        const TType* unsafePointer(const StackOffset offset, const std::size_t count) const
        {
            static_assert(alignof(TType) <= MaxStackAlignment, "stack pointer alignment exceeds MaxStackAlignment");
            checkRange(offset.value(), checkedMultiply(sizeof(TType), count));
            checkAligned(offset.value(), alignof(TType));
            const void* const raw = static_cast<const void*>(storage_->bytes.data() + offset.value());
            return static_cast<const TType*>(raw);
        }

        /// Compatibility wrapper for explicit low-level typed pointer access.
        template <typename TType>
        TType* pointer(const StackOffset offset, const std::size_t count)
        {
            return unsafePointer<TType>(offset, count);
        }

        /// Compatibility wrapper for explicit low-level typed pointer access.
        template <typename TType>
        const TType* pointer(const StackOffset offset, const std::size_t count) const
        {
            return unsafePointer<TType>(offset, count);
        }

        /// Returns a mutable typed pointer from a remote stack address.
        template <typename TType>
        TType* unsafePointer(const RemoteStackAddress<TType> address)
        {
            return unsafePointer<TType>(address.offset(), address.count());
        }

        /// Returns an immutable typed pointer from a remote stack address.
        template <typename TType>
        const TType* unsafePointer(const RemoteStackAddress<TType> address) const
        {
            return unsafePointer<TType>(address.offset(), address.count());
        }

        /// Compatibility wrapper for explicit low-level typed pointer access.
        template <typename TType>
        TType* pointer(const RemoteStackAddress<TType> address)
        {
            return unsafePointer(address);
        }

        /// Compatibility wrapper for explicit low-level typed pointer access.
        template <typename TType>
        const TType* pointer(const RemoteStackAddress<TType> address) const
        {
            return unsafePointer(address);
        }

      private:
        /// Multiplies two sizes and reports overflow.
        static std::size_t checkedMultiply(const std::size_t left, const std::size_t right)
        {
            if ((right != 0U) && (left > (MaxStackBytes / right)))
            {
                throw StackError{"stack size multiplication overflow"};
            }
            return left * right;
        }

        /// Allocates an aligned block from the top of the stack.
        std::size_t allocate(const std::size_t size, const std::size_t alignment)
        {
            const std::size_t offset = alignUp(top_, alignment);
            if ((offset > bottom_) || (size > (bottom_ - offset)))
            {
                throw StackError{"stack overflow"};
            }
            top_ = offset + size;
            return offset;
        }

        /// Allocates an aligned block from the high end of the stack.
        std::size_t allocateArray(const std::size_t size, const std::size_t alignment)
        {
            if (size > bottom_)
            {
                throw StackError{"stack overflow"};
            }
            const std::size_t rawOffset = bottom_ - size;
            const std::size_t offset = rawOffset & (~(alignment - 1U));
            if (offset < top_)
            {
                throw StackError{"stack overflow"};
            }
            bottom_ = offset;
            return offset;
        }

        /// Checks whether an offset satisfies a requested alignment.
        static void checkAligned(const std::size_t offset, const std::size_t alignment)
        {
            if ((offset % alignment) != 0U)
            {
                throw StackError{"stack pointer is misaligned"};
            }
        }

        /// Checks whether a byte range is valid for the current stack payload.
        void checkRange(const std::size_t offset, const std::size_t size) const
        {
            if ((offset > capacity_) || (size > (capacity_ - offset)))
            {
                throw StackError{"stack access out of range"};
            }
            const std::size_t end = offset + size;
            const bool lowRange = end <= top_;
            const bool highRange = (offset >= bottom_) && (end <= capacity_);
            if ((!lowRange) && (!highRange))
            {
                throw StackError{"stack access outside used extents"};
            }
        }

        /// Aligns a value to the next requested alignment boundary.
        static std::size_t alignUp(const std::size_t value, const std::size_t alignment) noexcept
        {
            const std::size_t mask = alignment - 1U;
            return (value + mask) & (~mask);
        }

        /// Heap-resident payload block. Keeping the bounded wire stack off the native call stack prevents
        /// recursive/nested RPC from exhausting platforms with small default thread stacks (notably Windows).
        struct alignas(MaxStackAlignment) Storage final
        {
            std::array<unsigned char, MaxStackBytes> bytes{};
        };

        /// Raw byte storage for the stack.
        std::unique_ptr<Storage> storage_;

        /// Current metadata top offset in bytes.
        std::size_t top_;

        /// Current array/data bottom offset in bytes.
        std::size_t bottom_;

        /// Logical stack capacity in bytes.
        std::size_t capacity_;
    };

    class Runtime;

    /// Describes one copy-back operation registered by an argument writer.
    struct CopyBackRecord final
    {
        /// Destination pointer in the caller process.
        void* destination;

        /// Offset of the source bytes in the argument stack.
        StackOffset offset;

        /// Number of bytes to copy back.
        std::size_t byteCount;
    };

    /// Writes arguments and return values to a stack.
    class CallWriter final
    {
      public:
        /// Creates a writer for a stack and optional runtime context.
        CallWriter(SharedStack& stack, Runtime* const runtime) noexcept
            : stack_{stack}, runtime_{runtime}, copyBacks_{}, copyBackCount_{0U}
        {
        }

        /// Writes one trivially copyable object to the stack.
        template <typename TType>
        void write(const TType& value)
        {
            static_cast<void>(stack_.pushObject(value));
        }

        /// Pushes an array into the stack.
        template <typename TType>
        StackBlock pushArray(const TType* const values, const std::size_t count)
        {
            return stack_.pushArray(values, count);
        }

        /// Pushes one value and returns its typed remote stack address.
        template <typename TType>
        RemoteStackAddress<TType> push(const TType& value)
        {
            return stack_.pushObjectAddress(value);
        }

        /// Pushes contiguous values and returns their typed remote stack address.
        template <typename TType>
        RemoteStackAddress<TType> push(const TType* const values, const std::size_t count)
        {
            return stack_.pushArrayAddress(values, count);
        }

        /// Allocates contiguous stack storage without copying caller bytes into the request.
        template <typename TType>
        RemoteStackAddress<TType> pushUninitialized(const std::size_t count)
        {
            const StackBlock block = stack_.pushUninitializedArray<TType>(count);
            return RemoteStackAddress<TType>{block.offset(), count};
        }

        /// Pushes a container with data() and size() and returns its typed remote stack address.
        template <typename TContainer>
        auto pushContainer(const TContainer& container)
            -> RemoteStackAddress<typename std::remove_const<typename TContainer::value_type>::type>
        {
            using ValueType = typename std::remove_const<typename TContainer::value_type>::type;
            return push<ValueType>(container.data(), container.size());
        }

        /// Pushes an iterator range and returns its typed remote stack address.
        template <typename TIterator>
        auto pushRange(TIterator first, TIterator last)
            -> RemoteStackAddress<typename std::remove_cv<typename std::iterator_traits<TIterator>::value_type>::type>
        {
            using Traits = std::iterator_traits<TIterator>;
            using ValueType = typename std::remove_cv<typename Traits::value_type>::type;
            using Category = typename Traits::iterator_category;
            static_assert(std::is_base_of<std::forward_iterator_tag, Category>::value,
                          "CallWriter::pushRange requires a forward iterator or stronger because it is a two-pass operation");
            std::size_t count = 0U;
            for (TIterator current = first; current != last; ++current)
            {
                ++count;
            }

            const StackBlock block = stack_.pushUninitializedArray<ValueType>(count);
            std::size_t index = 0U;
            for (TIterator current = first; current != last; ++current)
            {
                const ValueType value = *current;
                stack_.writeObjectAt(StackOffset{block.offset().value() + (index * sizeof(ValueType))}, value);
                ++index;
            }
            return RemoteStackAddress<ValueType>{block.offset(), count};
        }

        /// Returns a mutable pointer to data already pushed to the local outgoing stack.
        template <typename TType>
        TType* pointer(const RemoteStackAddress<TType> address)
        {
            return stack_.unsafePointer(address);
        }

        /// Registers a copy-back from stack storage into caller storage.
        template <typename TType>
        void copyBackOnReturn(TType* const destination, const StackBlock block, const std::size_t count)
        {
            const std::size_t byteCount = checkedCopyBackByteCount(sizeof(TType), count);
            if ((destination == nullptr) && (byteCount > 0U))
            {
                throw StackError{"copy-back destination is null"};
            }
            if (byteCount > block.size())
            {
                throw StackError{"copy-back byte count exceeds stack block size"};
            }
            if (copyBackCount_ >= copyBacks_.size())
            {
                throw StackError{"too many copy-back records"};
            }
            copyBacks_[copyBackCount_] = CopyBackRecord{destination, block.offset(), byteCount};
            ++copyBackCount_;
        }

        /// Non-throwing form of resolveCallback().
        template <typename TCallback>
        bool tryResolveCallback(TCallback localFunction, TCallback& remoteFunction) const noexcept;

        /// Resolves a registered local callback/function pointer to its peer-local function pointer.
        template <typename TCallback>
        TCallback resolveCallback(TCallback localFunction) const;

        /// Writes a callback descriptor for a function-pointer callback.
        template <typename TCallback>
        void writeCallback(TCallback callback);

        /// Writes an opaque pointer handle.
        template <typename TPointer>
        void writeHandle(TPointer pointer)
        {
            static_assert(std::is_pointer<TPointer>::value, "handles must be pointer types");
            std::uintptr_t value = 0U;
            mpcabi::detail::copyBytes(&value, &pointer, sizeof(pointer));
            write(value);
        }

        /// Performs all registered copy-backs from a returned argument stack.
        void performCopyBacks(const SharedStack& returnedStack) const
        {
            for (std::size_t index = 0U; index < copyBackCount_; ++index)
            {
                unsigned char* const destination = static_cast<unsigned char*>(copyBacks_[index].destination);
                returnedStack.copyBytesAt(copyBacks_[index].offset, destination, copyBacks_[index].byteCount);
            }
        }

        /// Returns the runtime used by this writer.
        Runtime* runtime() const noexcept
        {
            return runtime_;
        }

      private:
        /// Multiplies an element size and count for a copy-back byte count.
        static std::size_t checkedCopyBackByteCount(const std::size_t elementSize, const std::size_t count)
        {
            if ((count != 0U) && (elementSize > (std::numeric_limits<std::size_t>::max() / count)))
            {
                throw StackError{"copy-back byte count multiplication overflow"};
            }
            return elementSize * count;
        }

        /// Stack receiving serialized data.
        SharedStack& stack_;

        /// Runtime used to export callback objects.
        Runtime* runtime_;

        /// Fixed copy-back table.
        std::array<CopyBackRecord, 16U> copyBacks_;

        /// Number of valid copy-back records.
        std::size_t copyBackCount_;
    };

    /// Reads arguments and return values from a stack.
    class CallReader final
    {
      public:
        /// Creates a reader for a stack and optional runtime context.
        CallReader(SharedStack& stack, Runtime* const runtime) noexcept : stack_{stack}, runtime_{runtime}, cursor_{0U}
        {
        }

        /// Reads one trivially copyable object from the current cursor.
        template <typename TType>
        TType read()
        {
            static_assert(std::is_trivially_copyable<TType>::value, "stack objects must be trivially copyable");
            static_assert(alignof(TType) <= MaxStackAlignment, "stack reader alignment exceeds MaxStackAlignment");
            cursor_ = alignUp(cursor_, alignof(TType));
            const StackOffset offset{cursor_};
            cursor_ += sizeof(TType);
            return stack_.readObjectAt<TType>(offset);
        }

        /// Returns a mutable typed pointer into the stack.
        template <typename TType>
        TType* pointer(const StackOffset offset, const std::size_t count)
        {
            return stack_.unsafePointer<TType>(offset, count);
        }

        /// Returns an immutable typed pointer into the stack.
        template <typename TType>
        const TType* pointer(const StackOffset offset, const std::size_t count) const
        {
            return stack_.unsafePointer<TType>(offset, count);
        }

        /// Returns a mutable typed pointer from a remote stack address.
        template <typename TType>
        TType* pointer(const RemoteStackAddress<TType> address)
        {
            return stack_.unsafePointer(address);
        }

        /// Returns an immutable typed pointer from a remote stack address.
        template <typename TType>
        const TType* pointer(const RemoteStackAddress<TType> address) const
        {
            return stack_.unsafePointer(address);
        }

        /// Reads a callback descriptor and materializes a local slot.
        template <typename TCallback>
        TCallback readCallback();

        /// Reads an opaque pointer handle.
        template <typename TPointer>
        TPointer readHandle()
        {
            static_assert(std::is_pointer<TPointer>::value, "handles must be pointer types");
            const std::uintptr_t value = read<std::uintptr_t>();
            TPointer pointer{};
            mpcabi::detail::copyBytes(&pointer, &value, sizeof(pointer));
            return pointer;
        }

        /// Returns the runtime used by this reader.
        Runtime* runtime() const noexcept
        {
            return runtime_;
        }

      private:
        /// Aligns a cursor to an object alignment.
        static std::size_t alignUp(const std::size_t value, const std::size_t alignment) noexcept
        {
            const std::size_t mask = alignment - 1U;
            return (value + mask) & (~mask);
        }

        /// Stack being read.
        SharedStack& stack_;

        /// Runtime used to allocate inbound callback slots.
        Runtime* runtime_;

        /// Current sequential read cursor in bytes.
        std::size_t cursor_;
    };

} // namespace mpcabi
