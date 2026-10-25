// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// The stacks that carry the arguments and the result of a call: CallWriter fills one and CallReader reads it.

#pragma once

#include <cstddef>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/detail/object_representation.hpp>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <new>
#include <type_traits>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// A byte offset from the start of a stack.
    class StackOffset final
    {
      public:
        constexpr StackOffset() noexcept : value_{0U} {}

        explicit constexpr StackOffset(const std::size_t value) noexcept : value_{value} {}

        constexpr std::size_t value() const noexcept
        {
            return value_;
        }

      private:
        std::size_t value_;
    };

    /// A block of a stack: its offset and its size in bytes.
    class StackBlock final
    {
      public:
        constexpr StackBlock() noexcept : offset_{}, size_{0U} {}

        constexpr StackBlock(const StackOffset offset, const std::size_t size) noexcept : offset_{offset}, size_{size}
        {
        }

        constexpr StackOffset offset() const noexcept
        {
            return offset_;
        }

        constexpr std::size_t size() const noexcept
        {
            return size_;
        }

      private:
        StackOffset offset_;
        std::size_t size_;
    };

    /// The stack of the arguments or the result of a call, of fixed capacity: values from the low end, data from the
    /// high end.
    ///
    /// The payload takes exactly capacity() bytes of the heap, aligned to MaxStackAlignment, so that nested calls
    /// cannot exhaust small default thread stacks (notably on Windows). It is never value-initialized: only the used
    /// extents, [0, topBytes()) and [bottomOffset(), capacity()), are read or copied.
    class SharedStack final
    {
      public:
        /// Creates an empty stack of `capacity` bytes. Throws StackError (InvalidArgument) when `capacity` exceeds
        /// MaxStackBytes.
        explicit SharedStack(const std::size_t capacity = DefaultStackBytes)
            : storage_{allocateStorage(capacity)}, top_{0U}, bottom_{capacity}, capacity_{capacity}
        {
        }

        /// Copies the used extents of `other`.
        SharedStack(const SharedStack& other)
            : storage_{allocateStorage(other.capacity_)}, top_{other.top_}, bottom_{other.bottom_},
              capacity_{other.capacity_}
        {
            copyUsedExtentsFrom(other);
        }

        /// Copies the used extents of `other`, reallocating only when the capacities differ; a failed allocation leaves
        /// this stack unchanged.
        SharedStack& operator=(const SharedStack& other)
        {
            if (this != &other)
            {
                if (capacity_ != other.capacity_)
                {
                    storage_ = allocateStorage(other.capacity_);
                    capacity_ = other.capacity_;
                }
                top_ = other.top_;
                bottom_ = other.bottom_;
                copyUsedExtentsFrom(other);
            }
            return *this;
        }

        /// The extents, for restore().
        struct Checkpoint final
        {
            std::size_t top;
            std::size_t bottom;
        };

        Checkpoint checkpoint() const noexcept
        {
            return Checkpoint{top_, bottom_};
        }

        void restore(const Checkpoint checkpoint) noexcept
        {
            top_ = checkpoint.top;
            bottom_ = checkpoint.bottom;
        }

        void clear() noexcept
        {
            top_ = 0U;
            bottom_ = capacity_;
        }

        std::size_t capacity() const noexcept
        {
            return capacity_;
        }

        /// Bytes of the values and of the data.
        std::size_t used() const noexcept
        {
            return top_ + (capacity_ - bottom_);
        }

        /// Bytes of the values, from offset 0.
        std::size_t topBytes() const noexcept
        {
            return top_;
        }

        /// Offset of the data, which ends at capacity().
        std::size_t bottomOffset() const noexcept
        {
            return bottom_;
        }

        /// setExtents(used, capacity()).
        void setUsed(const std::size_t used)
        {
            setExtents(used, capacity_);
        }

        /// Sets the extents of a stack whose bytes were loaded from elsewhere. Throws StackError (InvalidArgument) for
        /// extents out of range.
        void setExtents(const std::size_t topBytes, const std::size_t bottomOffset)
        {
            if ((topBytes > capacity_) || (bottomOffset > capacity_) || (topBytes > bottomOffset))
            {
                throw StackError{LastErrorCode::InvalidArgument, "stack used extents are invalid"};
            }
            top_ = topBytes;
            bottom_ = bottomOffset;
        }

        /// The storage; null for capacity 0.
        unsigned char* data() noexcept
        {
            return storage_.get();
        }

        const unsigned char* data() const noexcept
        {
            return storage_.get();
        }

        // NOLINTBEGIN(bugprone-sizeof-expression): a pointer type's size is meant
        /// Pushes one trivially copyable object and returns its stack block.
        template <typename TType>
        StackBlock pushObject(const TType& value)
        {
            static_assert(std::is_trivially_copyable<TType>::value, "stack objects must be trivially copyable");
            static_assert(alignof(TType) <= MaxStackAlignment, "stack object alignment exceeds MaxStackAlignment");
            const std::size_t offset = allocate(sizeof(TType), alignof(TType));
            mpcabi::detail::copyBytes(storage_.get() + offset, static_cast<const void*>(&value),
                                      sizeof(TType)); // NOLINT(bugprone-multi-level-implicit-pointer-conversion)
            return StackBlock{StackOffset{offset}, sizeof(TType)};
        }
        // NOLINTEND(bugprone-sizeof-expression)

        /// Pushes an array of trivially copyable objects and returns its stack block.
        template <typename TType>
        StackBlock pushArray(const TType* const values, const std::size_t count)
        {
            static_assert(std::is_trivially_copyable<TType>::value, "stack arrays must be trivially copyable");
            static_assert(alignof(TType) <= MaxStackAlignment, "stack array alignment exceeds MaxStackAlignment");
            if ((values == nullptr) && (count > 0U))
            {
                throw StackError{LastErrorCode::InvalidArgument, "stack array source is null"};
            }
            const StackBlock block = pushUninitializedArray<TType>(count);
            if ((values != nullptr) && (block.size() > 0U))
            {
                mpcabi::detail::copyBytes(storage_.get() + block.offset().value(), values, block.size());
            }
            return block;
        }

        /// Allocates an uninitialized array block for low-level writers that fill it immediately.
        template <typename TType>
        StackBlock pushUninitializedArray(const std::size_t count)
        {
            static_assert(std::is_trivially_copyable<TType>::value, "stack arrays must be trivially copyable");
            static_assert(alignof(TType) <= MaxStackAlignment, "stack array alignment exceeds MaxStackAlignment");
            const std::size_t bytes = checkedMultiply(sizeof(TType), count, LastErrorCode::Exhausted);
            const std::size_t offset = allocateArray(bytes, alignof(TType));
            return StackBlock{StackOffset{offset}, bytes};
        }

        // NOLINTBEGIN(bugprone-sizeof-expression): a pointer type's size is meant
        /// The object at `offset`. Throws StackError (InvalidArgument) outside the extents.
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
            mpcabi::detail::copyBytes(bytes.data, storage_.get() + offset.value(), sizeof(TType));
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
                          "C++17 stack deserialization without compiler bit-cast support requires a "
                          "default-constructible wire type");
            TType value{};
            mpcabi::detail::copyBytes(static_cast<void*>(&value), bytes.data,
                                      sizeof(TType)); // NOLINT(bugprone-multi-level-implicit-pointer-conversion)
            return value;
#endif
        }
        // NOLINTEND(bugprone-sizeof-expression)

        /// Writes a trivially copyable object to an already allocated stack offset.
        template <typename TType>
        void writeObjectAt(const StackOffset offset, const TType& value)
        {
            static_assert(std::is_trivially_copyable<TType>::value, "stack objects must be trivially copyable");
            static_assert(alignof(TType) <= MaxStackAlignment, "stack object alignment exceeds MaxStackAlignment");
            checkAligned(offset.value(), alignof(TType));
            checkRange(offset.value(), sizeof(TType));
            mpcabi::detail::copyBytes(storage_.get() + offset.value(), static_cast<const void*>(&value),
                                      sizeof(TType)); // NOLINT(bugprone-multi-level-implicit-pointer-conversion)
        }

        /// Copies bytes from an already allocated stack range.
        void copyBytesAt(const StackOffset offset, void* const destination, const std::size_t byteCount) const
        {
            checkRange(offset.value(), byteCount);
            if (byteCount > 0U)
            {
                mpcabi::detail::copyBytes(destination, storage_.get() + offset.value(), byteCount);
            }
        }

        /// The `count` elements at `offset`. Throws StackError (InvalidArgument) outside the extents or misaligned for
        /// TType.
        template <typename TType>
        TType* unsafePointer(const StackOffset offset, const std::size_t count)
        {
            static_assert(alignof(TType) <= MaxStackAlignment, "stack pointer alignment exceeds MaxStackAlignment");
            checkRange(offset.value(), checkedMultiply(sizeof(TType), count, LastErrorCode::InvalidArgument));
            checkAligned(offset.value(), alignof(TType));
            void* const raw = static_cast<void*>(storage_.get() + offset.value());
            return static_cast<TType*>(raw);
        }

        /// unsafePointer() for reading only.
        template <typename TType>
        const TType* unsafePointer(const StackOffset offset, const std::size_t count) const
        {
            static_assert(alignof(TType) <= MaxStackAlignment, "stack pointer alignment exceeds MaxStackAlignment");
            checkRange(offset.value(), checkedMultiply(sizeof(TType), count, LastErrorCode::InvalidArgument));
            checkAligned(offset.value(), alignof(TType));
            const void* const raw = static_cast<const void*>(storage_.get() + offset.value());
            return static_cast<const TType*>(raw);
        }

      private:
        /// Multiplies two sizes; a product above MaxStackBytes throws StackError with `code`: Exhausted for an
        /// allocation, InvalidArgument for an access.
        static std::size_t checkedMultiply(const std::size_t left, const std::size_t right, const LastErrorCode code)
        {
            if ((right != 0U) && (left > (MaxStackBytes / right)))
            {
                throw StackError{code, "stack size multiplication overflow"};
            }
            return left * right;
        }

        /// Allocates an aligned block from the top of the stack.
        std::size_t allocate(const std::size_t size, const std::size_t alignment)
        {
            const std::size_t offset = alignUp(top_, alignment);
            if ((offset > bottom_) || (size > (bottom_ - offset)))
            {
                throw StackError{LastErrorCode::Exhausted, "stack overflow"};
            }
            top_ = offset + size;
            return offset;
        }

        /// Allocates an aligned block from the high end of the stack.
        std::size_t allocateArray(const std::size_t size, const std::size_t alignment)
        {
            if (size > bottom_)
            {
                throw StackError{LastErrorCode::Exhausted, "stack overflow"};
            }
            const std::size_t rawOffset = bottom_ - size;
            const std::size_t offset = rawOffset & (~(alignment - 1U));
            if (offset < top_)
            {
                throw StackError{LastErrorCode::Exhausted, "stack overflow"};
            }
            bottom_ = offset;
            return offset;
        }

        /// Throws StackError (InvalidArgument) unless `offset` is a multiple of `alignment`.
        static void checkAligned(const std::size_t offset, const std::size_t alignment)
        {
            if ((offset % alignment) != 0U)
            {
                throw StackError{LastErrorCode::InvalidArgument, "stack pointer is misaligned"};
            }
        }

        /// Throws StackError (InvalidArgument) unless [offset, offset + size) lies inside one of the used extents.
        void checkRange(const std::size_t offset, const std::size_t size) const
        {
            if ((offset > capacity_) || (size > (capacity_ - offset)))
            {
                throw StackError{LastErrorCode::InvalidArgument, "stack access out of range"};
            }
            const std::size_t end = offset + size;
            const bool lowRange = end <= top_;
            const bool highRange = (offset >= bottom_) && (end <= capacity_);
            if ((!lowRange) && (!highRange))
            {
                throw StackError{LastErrorCode::InvalidArgument, "stack access outside used extents"};
            }
        }

        /// `value` rounded up to a multiple of `alignment`, a power of two.
        static std::size_t alignUp(const std::size_t value, const std::size_t alignment) noexcept
        {
            const std::size_t mask = alignment - 1U;
            return (value + mask) & (~mask);
        }

        /// Frees storage with the aligned operator delete[] that matches allocateStorage().
        struct StorageDeleter final
        {
            void operator()(unsigned char* const bytes) const noexcept
            {
                ::operator delete[](bytes, std::align_val_t{MaxStackAlignment});
            }
        };

        using Storage = std::unique_ptr<unsigned char[], StorageDeleter>;

        /// Allocates `capacity` uninitialized bytes, none for a capacity of 0. Throws StackError (InvalidArgument)
        /// above MaxStackBytes and std::bad_alloc when memory runs out.
        static Storage allocateStorage(const std::size_t capacity)
        {
            if (capacity > MaxStackBytes)
            {
                throw StackError{LastErrorCode::InvalidArgument, "stack capacity exceeds MaxStackBytes"};
            }
            if (capacity == 0U)
            {
                return Storage{};
            }
            return Storage{
                static_cast<unsigned char*>(::operator new[](capacity, std::align_val_t{MaxStackAlignment}))};
        }

        /// Copies the used extents of `other`, whose capacity and extents this stack already has.
        void copyUsedExtentsFrom(const SharedStack& other) noexcept
        {
            if (top_ > 0U)
            {
                mpcabi::detail::copyBytes(storage_.get(), other.storage_.get(), top_);
            }
            if (bottom_ < capacity_)
            {
                mpcabi::detail::copyBytes(storage_.get() + bottom_, other.storage_.get() + bottom_,
                                          capacity_ - bottom_);
            }
        }

        Storage storage_;

        std::size_t top_;
        std::size_t bottom_;
        std::size_t capacity_;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
