// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Address ranges for heap tests: whether a range is free, a base that the mappings a process places itself do not
// take, heaps at a given base, and the error of a heap whose range is taken.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/heap/error.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/virtual_memory.hpp>
#include <string>
#include <utility>

namespace mpcabi::test
{

    /// True when [base, base + bytes) can be reserved, so no mapping or reservation of this process lies there.
    inline bool rangeIsFree(void* const base, const std::size_t bytes)
    {
        try
        {
            const mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserveAt(base, bytes);
            return window.valid();
        }
        catch (const mpcabi::os::Error&)
        {
            return false;
        }
    }

    /// A base in the upper half of the 64-bit user address space where `bytes` are free, as the multiprocess fault
    /// tests use: far from where the operating system puts the mappings it places itself, which a range it has just
    /// handed out and taken back would attract. Null when no candidate is free.
    inline void* freeHighBase(const std::size_t bytes)
    {
        constexpr std::uintptr_t firstCandidate = static_cast<std::uintptr_t>(0x5C0000000000ULL);
        constexpr std::uintptr_t candidateStride = static_cast<std::uintptr_t>(0x10000000ULL);
        for (std::uintptr_t index = 0U; index < 16U; ++index)
        {
            void* const candidate =
                mpcabi::detail::pointerFromAddress<void>(firstCandidate + (index * candidateStride));
            if (rangeIsFree(candidate, bytes))
            {
                return candidate;
            }
        }
        return nullptr;
    }

    /// HeapOptions with only fixedBaseAddress set.
    inline mpcabi::heap::HeapOptions atBase(void* const base) noexcept
    {
        mpcabi::heap::HeapOptions options{};
        options.fixedBaseAddress = base;
        return options;
    }

    /// Creates heap `name` at `base`, null for one the operating system chooses, and returns its SharedHeap, for tests
    /// of the handle itself.
    inline mpcabi::heap::SharedHeap ownedHeap(const std::string& name, const std::size_t reservedBytes,
                                              const std::size_t segmentBytes, const std::size_t maxSegments,
                                              void* const base = nullptr)
    {
        mpcabi::heap::ServerHeap server{name, reservedBytes, segmentBytes, maxSegments, atBase(base)};
        return std::move(server.heap());
    }

    /// True when `error` reports that a heap could not reserve its window at a given base, as an open in the owner's
    /// process does at the owner's base: every check before the reservation passed.
    inline bool isWindowConflict(const mpcabi::heap::HeapError& error) noexcept
    {
        return (error.code() == mpcabi::detail::LastErrorCode::OsError) &&
               (std::strstr(error.what(), "shared heap window at ") != nullptr);
    }

} // namespace mpcabi::test
