// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// A C++17 allocator that takes its storage from a shared heap.

#pragma once

#include <cstddef>
#include <limits>
#include <mpcabi/config.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <new>
#include <type_traits>

namespace mpcabi::heap
{
    MPCABI_BEGIN_NAMESPACE

    /// C++17 allocator that takes storage from a SharedHeap, which must outlive it.
    template <typename T>
    class SharedHeapAllocator
    {
      public:
        using value_type = T;

        /// An allocator without a heap: allocate() throws std::bad_alloc.
        SharedHeapAllocator() noexcept : heap_{nullptr} {}

        explicit SharedHeapAllocator(SharedHeap& heap) noexcept : heap_{&heap} {}

        template <typename TOther>
        SharedHeapAllocator(const SharedHeapAllocator<TOther>& other) noexcept : heap_{other.heap()}
        {
        }

        /// SharedHeap::malloc of `n` objects.
        /// \throws std::bad_alloc without a heap, for alignof(T) above DefaultAlignment, when the size overflows, and
        /// when malloc returns null, whose reason the last error holds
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
            if (n > ((std::numeric_limits<std::size_t>::max)() / sizeof(T)))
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

        /// SharedHeap::free; nothing without a heap.
        void deallocate(T* const pointer, const std::size_t n) noexcept
        {
            static_cast<void>(n);
            if (heap_ != nullptr)
            {
                heap_->free(pointer);
            }
        }

        SharedHeap* heap() const noexcept
        {
            return heap_;
        }

        template <typename TOther>
        struct rebind
        {
            using other = SharedHeapAllocator<TOther>;
        };

      private:
        template <typename>
        friend class SharedHeapAllocator;

        SharedHeap* heap_;
    };

    /// True when both allocators use the same heap.
    template <typename TLeft, typename TRight>
    bool operator==(const SharedHeapAllocator<TLeft>& left, const SharedHeapAllocator<TRight>& right) noexcept
    {
        return left.heap() == right.heap();
    }

    template <typename TLeft, typename TRight>
    bool operator!=(const SharedHeapAllocator<TLeft>& left, const SharedHeapAllocator<TRight>& right) noexcept
    {
        return !(left == right);
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap
