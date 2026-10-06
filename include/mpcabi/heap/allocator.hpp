// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from allocator.hpp.

#pragma once

#include <cstddef>
#include <limits>
#include <mpcabi/heap/shared_heap.hpp>
#include <new>
#include <type_traits>

namespace mpcabi::heap
{

    /// C++17 allocator that obtains storage from a SharedHeap handle.
    template <typename T>
    class SharedHeapAllocator
    {
      public:
        /// Allocated value type.
        using value_type = T;

        /// Creates an allocator not bound to a heap.
        SharedHeapAllocator() noexcept : heap_{nullptr} {}

        /// Creates an allocator bound to a heap handle.
        explicit SharedHeapAllocator(SharedHeap& heap) noexcept : heap_{&heap} {}

        /// Rebinds an allocator from another value type.
        template <typename TOther>
        SharedHeapAllocator(const SharedHeapAllocator<TOther>& other) noexcept : heap_{other.heap()}
        {
        }

        /// Allocates storage for n objects.
        T* allocate(const std::size_t n)
        {
            if (heap_ == nullptr)
            {
                throw std::bad_alloc{};
            }
            if constexpr (alignof(T) > DefaultAlignment)
            {
                throw std::bad_alloc{};
            }
            if (n > (std::numeric_limits<std::size_t>::max() / sizeof(T)))
            {
                throw std::bad_alloc{};
            }
            void* const pointer = heap_->malloc(n * sizeof(T));
            if (pointer == nullptr)
            {
                throw std::bad_alloc{};
            }
            return static_cast<T*>(pointer);
        }

        /// Releases storage for n objects.
        void deallocate(T* const pointer, const std::size_t n) noexcept
        {
            static_cast<void>(n);
            if (heap_ != nullptr)
            {
                heap_->free(pointer);
            }
        }

        /// Returns the underlying heap handle.
        SharedHeap* heap() const noexcept
        {
            return heap_;
        }

        /// Rebinds this allocator to another value type.
        template <typename TOther>
        struct rebind
        {
            /// Allocator type rebound to TOther.
            using other = SharedHeapAllocator<TOther>;
        };

      private:
        template <typename>
        friend class SharedHeapAllocator;

        /// Non-owning heap handle.
        SharedHeap* heap_;
    };

    /// Compares two heap allocators for equality.
    template <typename TLeft, typename TRight>
    bool operator==(const SharedHeapAllocator<TLeft>& left, const SharedHeapAllocator<TRight>& right) noexcept
    {
        return left.heap() == right.heap();
    }

    /// Compares two heap allocators for inequality.
    template <typename TLeft, typename TRight>
    bool operator!=(const SharedHeapAllocator<TLeft>& left, const SharedHeapAllocator<TRight>& right) noexcept
    {
        return !(left == right);
    }

} // namespace mpcabi::heap
