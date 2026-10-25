// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The state behind a SharedHeap handle: everything a heap holds in this process. Internal to mpcabi; not
// installed, so no public header depends on the layout, registry, mutex or shared-memory types it uses.

#pragma once

#include <array>
#include <mpcabi/config.hpp>
#include <mpcabi/heap/detail/fault_registry.hpp>
#include <mpcabi/heap/detail/shared_structs.hpp>
#include <mpcabi/heap/limits.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/os/virtual_memory.hpp>
#include <mpcabi/thread/shared_mutex.hpp>
#include <optional>
#include <string>

namespace mpcabi::heap::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// One heap mapped into this process. The members are declared in the order a heap acquires them; the destructor
    /// gives them up in the reverse order.
    struct HeapState final
    {
        HeapState() noexcept;

        /// Closes the heap: the lock handle, then the registration (the window is detached from the fault backend,
        /// every segment view becomes an inaccessible reservation and the owner removes its segment names), then the
        /// owner's control name, the control mapping, the window and the backend reference.
        ~HeapState() noexcept;

        HeapState(const HeapState&) = delete;
        HeapState& operator=(const HeapState&) = delete;
        HeapState(HeapState&&) = delete;
        HeapState& operator=(HeapState&&) = delete;

        /// Reference on the process-wide fault backend; given up last, once the registration detached the window.
        FaultBackendReference backend;

        /// The heap's address range [geometry.base, geometry.base + geometry.reservedBytes), reserved in granules of
        /// one segment. Released once every segment view in it went back to a reservation.
        os::VirtualAddressWindow window;

        /// The control object, mapped where the operating system chose.
        os::SharedMemory controlMemory;

        /// The mapped control block, null until the control object exists. Only the segment count, the segment
        /// records, the lock and the initialization fields are read after the geometry snapshot.
        HeapControlBlock* control;

        /// The validated geometry; the shared copy in the control block is never read again. Segment i lives at
        /// geometry.base + i * geometry.segmentBytes.
        HeapGeometry geometry;

        /// The only mapper of the heap's segments in this process. Ends before the control mapping, whose segment
        /// records the fault backends read through it.
        HeapRegistration registration;

        /// Handle on control->lock, opened once the lock word is initialized.
        std::optional<thread::SharedMutexRef> lock;

        /// True in the process that created the heap: it adds segments and removes the heap's names when it closes.
        bool owner;

        /// The heap name, null-terminated.
        std::array<char, MaxHeapNameBytes> name;

        /// Namespace and permissions of every object of the heap: the control object, the segments and the lock. A
        /// security descriptor points into `securityDescriptor`.
        os::ObjectAccess access;

        /// The caller's SDDL string, copied (keepAccess).
        std::string securityDescriptor;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap::detail
