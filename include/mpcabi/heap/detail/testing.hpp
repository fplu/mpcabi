// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Test hooks for heap creation, owner-death recovery and segment mapping. Not part of the API.

#pragma once

#include <cstddef>
#include <mpcabi/config.hpp>
#include <mpcabi/heap/detail/fault_registry.hpp>
#include <mpcabi/heap/detail/shared_structs.hpp>
#include <mpcabi/heap/shared_heap.hpp>

namespace mpcabi::heap::detail
{
    MPCABI_BEGIN_NAMESPACE

    struct MPCABI_API HeapTestAccess final
    {
        /// See setOpenPauseForTest, setCreationPauseForTest and setCreationFailureForTest.
        using Pause = void (*)(void* context);

        /// Locks the heap and returns still holding the lock, like a process that dies inside a heap operation.
        /// With `corrupt`, also breaks the first block header of the first segment, so the next locker finds the
        /// allocator inconsistent and retires the heap. Returns false when the lock was not acquired.
        static bool lockAndAbandon(SharedHeap& heap, bool corrupt) noexcept;

        /// Unmaps segment `index` in this process only, so the next touch goes through the fault backend; the range
        /// stays reserved, and the segment and its name stay (HeapRegistration::forgetForTest). False when the
        /// segment is not mapped here.
        static bool forgetSegmentMapping(SharedHeap& heap, std::size_t index) noexcept;

        /// forgetSegmentMapping, then removes the segment's name (POSIX) or closes this process's section handle
        /// (Windows), so this process can map the segment again only while another process keeps it.
        static bool destroySegmentForTest(SharedHeap& heap, std::size_t index) noexcept;

        /// The heap's control block, which tests may change to check that the heap validates it. Restore every changed
        /// field before the heap is closed.
        static HeapControlBlock& control(SharedHeap& heap) noexcept;

        /// The fault backend running in this process: for userfaultfd, whether it runs in user-mode-only mode.
        static FaultBackendMode faultBackendMode() noexcept;

        /// Makes SharedHeap::open call `pause(context)` once it has reserved the window and before it maps the
        /// control object again, so a test can change the published geometry in between; a null `pause` removes it.
        /// Never set in production. Not synchronized with opens running on other threads.
        static void setOpenPauseForTest(Pause pause, void* context) noexcept;

        /// Makes SharedHeap::create call `pause(context)` once segment 0 exists and before the heap is published:
        /// inside the creation of the control object on Linux, with the initialization gate held on Windows. An
        /// exception from `pause` fails the creation; a null `pause` removes it. Never set in production. Not
        /// synchronized with creations running on other threads.
        static void setCreationPauseForTest(Pause pause, void* context) noexcept;

        /// Makes SharedHeap::create fail once segment 0 exists: the control block says Failed while `pause(context)`
        /// runs, then create throws HeapError(RuntimeError). The control object exists during `pause`, on Linux only
        /// without atomic publication. A null `pause` removes it. Never set in production. Not synchronized with
        /// creations running on other threads.
        static void setCreationFailureForTest(Pause pause, void* context) noexcept;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap::detail
