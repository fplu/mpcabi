// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements fault_mapping_registry.cpp.

#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/detail/static_string.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <mpcabi/heap/limits.hpp>
#include <mpcabi/heap/shared_structs.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <thread>

namespace mpcabi::heap
{
    namespace
    {
        /// Maximum number of simultaneously registered raw-pointer heap windows.
        constexpr std::size_t MaxRegisteredFaultHeaps = 16U;

        /// Free registry slot state.
        constexpr std::uint32_t RegistrySlotFree = 0U;

        /// Registry slot being initialized.
        constexpr std::uint32_t RegistrySlotInitializing = 1U;

        /// Registry slot visible to the fault resolver.
        constexpr std::uint32_t RegistrySlotActive = 2U;

        /// Registry slot is being removed and is no longer claimable by new resolvers.
        constexpr std::uint32_t RegistrySlotUnregistering = 3U;

        /// Segment has not been mapped by the lazy resolver.
        constexpr std::uint32_t SegmentMappingUnmapped = 0U;

        /// Segment is currently being mapped by one fault resolver invocation.
        constexpr std::uint32_t SegmentMappingInProgress = 1U;

        /// Segment was mapped by the lazy resolver.
        constexpr std::uint32_t SegmentMappingMapped = 2U;

        /// Bounded spin budget for concurrent first-fault races on the same segment.
        constexpr std::size_t MaxConcurrentMappingSpinCount = 65536U;

        /// Bounded spin interval before yielding while waiting for in-flight slot users.
        constexpr std::size_t ResolverDrainYieldInterval = 1024U;

        /// Stores one process-local registered heap window.
        struct RegisteredHeap final
        {
            /// Registry slot state.
            std::atomic<std::uint32_t> state;

            /// Heap root name.
            std::array<char, MaxHeapNameBytes> name;

            /// Shared control block pointer kept mapped by the owning heap handle.
            std::atomic<HeapControlBlock*> control;

            /// Number of resolvers or snapshots currently reading this slot.
            std::atomic<std::uint32_t> activeUsers;

            /// Segments known to be mapped by a heap handle outside this registry.
            std::array<std::atomic<std::uint32_t>, MaxHeapSegmentCount> externallyMapped;

            /// Lazy resolver state for each segment.
            std::array<std::atomic<std::uint32_t>, MaxHeapSegmentCount> lazyState;

            /// Lazily mapped segments opened by the fault resolver.
            std::array<os::RawSharedMemoryMapping, MaxHeapSegmentCount> lazyMappings;
        };

        /// Result from probing one address in the registry.
        struct RegistryProbe final
        {
            /// Address classification.
            FaultAddressResolution resolution;

            /// Acquired slot reference when a resolver should map this segment.
            RegisteredHeap* slot;

            /// Target segment index.
            std::size_t segmentIndex;
        };

        /// Process-local fixed heap registry. Resolver operations use only atomics.
        std::array<RegisteredHeap, MaxRegisteredFaultHeaps> gRegistry{};

        /// Copies a bounded C string into a fixed storage field.
        void copyFixedString(std::array<char, MaxHeapNameBytes>& target, const char* const source) noexcept
        {
            target.fill('\0');
            if (source == nullptr)
            {
                return;
            }
            std::size_t index = 0U;
            while ((index + 1U < target.size()) && (source[index] != '\0'))
            {
                target[index] = source[index];
                ++index;
            }
        }

        /// Returns the shared-memory name of a segment from the common heap name and object id.
        mpcabi::detail::StaticString<160U> segmentNameFromId(const std::array<char, MaxHeapNameBytes>& heapName,
                                                             const std::uint32_t objectId) noexcept
        {
            mpcabi::detail::StaticString<160U> result{};
            result.append(heapName.data());
            result.append(".heap.segment.");
            result.appendUnsigned(objectId);
            return result;
        }

        /// Returns true when an address lies in a half-open byte interval.
        bool containsAddress(const std::uintptr_t address, const std::uintptr_t base, const std::size_t bytes) noexcept
        {
            return (address >= base) && ((address - base) < bytes);
        }

        /// Returns true when a registry slot is visible and names the requested control block.
        bool activeControlMatches(const RegisteredHeap& slot, const HeapControlBlock& control) noexcept
        {
            return (slot.state.load(std::memory_order_acquire) == RegistrySlotActive) &&
                   (slot.control.load(std::memory_order_acquire) == &control);
        }

        /// Acquires a transient lifetime reference on an active registry slot.
        bool acquireActiveSlot(RegisteredHeap& slot) noexcept
        {
            if (slot.state.load(std::memory_order_acquire) != RegistrySlotActive)
            {
                return false;
            }
            const std::uint32_t previous = slot.activeUsers.fetch_add(1U, std::memory_order_acq_rel);
            if (previous == std::numeric_limits<std::uint32_t>::max())
            {
                slot.activeUsers.fetch_sub(1U, std::memory_order_acq_rel);
                return false;
            }
            if (slot.state.load(std::memory_order_acquire) != RegistrySlotActive)
            {
                slot.activeUsers.fetch_sub(1U, std::memory_order_acq_rel);
                return false;
            }
            return true;
        }

        /// Releases a transient lifetime reference on a registry slot.
        void releaseSlot(RegisteredHeap& slot) noexcept
        {
            slot.activeUsers.fetch_sub(1U, std::memory_order_acq_rel);
        }

        /// Waits until all active readers and resolvers have left a slot being unregistered.
        void waitForSlotUsersToDrain(const RegisteredHeap& slot) noexcept
        {
            std::size_t spinCount = 0U;
            while (slot.activeUsers.load(std::memory_order_acquire) != 0U)
            {
                ++spinCount;
                if ((spinCount % ResolverDrainYieldInterval) == 0U)
                {
                    std::this_thread::yield();
                }
                else
                {
                    std::atomic_signal_fence(std::memory_order_seq_cst);
                }
            }
        }

        /// Resets per-segment atomic flags in a slot being initialized.
        void resetSegmentFlags(RegisteredHeap& slot) noexcept
        {
            for (std::size_t index = 0U; index < MaxHeapSegmentCount; ++index)
            {
                slot.externallyMapped[index].store(0U, std::memory_order_relaxed);
                slot.lazyState[index].store(SegmentMappingUnmapped, std::memory_order_relaxed);
            }
        }

        /// Claims responsibility for mapping one segment, or observes the result from another resolver.
        FaultAddressResolution claimSegmentMapping(RegisteredHeap& slot, const std::size_t segmentIndex) noexcept
        {
            for (std::size_t attempt = 0U; attempt < MaxConcurrentMappingSpinCount; ++attempt)
            {
                if (slot.state.load(std::memory_order_acquire) != RegistrySlotActive)
                {
                    return FaultAddressResolution::MappingFailed;
                }
                std::uint32_t state = slot.lazyState[segmentIndex].load(std::memory_order_acquire);
                if (state == SegmentMappingMapped)
                {
                    return FaultAddressResolution::AlreadyMappedCommittedRange;
                }
                if (state == SegmentMappingUnmapped)
                {
                    if (slot.lazyState[segmentIndex].compare_exchange_strong(
                            state, SegmentMappingInProgress, std::memory_order_acq_rel, std::memory_order_acquire))
                    {
                        return FaultAddressResolution::MappedCommittedRange;
                    }
                }
                std::atomic_signal_fence(std::memory_order_seq_cst);
            }
            return FaultAddressResolution::MappingFailed;
        }

        /// Probes a fault address without creating mappings.
        RegistryProbe probeRegisteredHeap(const void* const address, const bool keepMappingCandidate) noexcept
        {
            const std::uintptr_t target = mpcabi::detail::addressFromPointer(address);
            for (RegisteredHeap& candidate : gRegistry)
            {
                if (!acquireActiveSlot(candidate))
                {
                    continue;
                }
                HeapControlBlock* const control = candidate.control.load(std::memory_order_acquire);
                if ((control == nullptr) || (control->magic.load(std::memory_order_acquire) != HeapControlMagic))
                {
                    releaseSlot(candidate);
                    continue;
                }
                const std::uintptr_t base = static_cast<std::uintptr_t>(control->fixedBaseAddress);
                const std::size_t reservedBytes = static_cast<std::size_t>(control->reservedBytes);
                if ((base == 0U) || (!containsAddress(target, base, reservedBytes)))
                {
                    releaseSlot(candidate);
                    continue;
                }
                const std::size_t segmentBytes = static_cast<std::size_t>(control->segmentBytes);
                if (segmentBytes == 0U)
                {
                    releaseSlot(candidate);
                    return RegistryProbe{FaultAddressResolution::InReservedButUncommitted, nullptr, 0U};
                }
                const std::size_t relative = static_cast<std::size_t>(target - base);
                const std::size_t index = relative / segmentBytes;
                if (index >= MaxHeapSegmentCount)
                {
                    releaseSlot(candidate);
                    return RegistryProbe{FaultAddressResolution::InReservedButUncommitted, nullptr, 0U};
                }
                const SegmentRecord& record = control->segments[index];
                const bool committed = (record.active.load(std::memory_order_acquire) != 0U) &&
                                       (record.committed.load(std::memory_order_acquire) != 0U);
                if (!committed)
                {
                    releaseSlot(candidate);
                    return RegistryProbe{FaultAddressResolution::InReservedButUncommitted, nullptr, 0U};
                }
                if ((candidate.externallyMapped[index].load(std::memory_order_acquire) != 0U) ||
                    (candidate.lazyState[index].load(std::memory_order_acquire) == SegmentMappingMapped))
                {
                    releaseSlot(candidate);
                    return RegistryProbe{FaultAddressResolution::AlreadyMappedCommittedRange, nullptr, index};
                }
                if (!keepMappingCandidate)
                {
                    releaseSlot(candidate);
                    return RegistryProbe{FaultAddressResolution::MappedCommittedRange, nullptr, index};
                }
                return RegistryProbe{FaultAddressResolution::MappedCommittedRange, &candidate, index};
            }
            return RegistryProbe{FaultAddressResolution::NotInRegisteredHeap, nullptr, 0U};
        }
    } // namespace

    /// \brief Implements registerFaultMappedHeap.
    FaultAddressResolution registerFaultMappedHeap(const char* const heapName, HeapControlBlock& control) noexcept
    {
        if ((control.fixedAddressRequired == 0U) || (control.fixedBaseAddress == 0U))
        {
            return FaultAddressResolution::NotInRegisteredHeap;
        }
        for (RegisteredHeap& slot : gRegistry)
        {
            if (activeControlMatches(slot, control))
            {
                return FaultAddressResolution::AlreadyMappedCommittedRange;
            }
        }
        for (RegisteredHeap& slot : gRegistry)
        {
            std::uint32_t expected = RegistrySlotFree;
            if (slot.state.compare_exchange_strong(expected, RegistrySlotInitializing, std::memory_order_acq_rel,
                                                   std::memory_order_acquire))
            {
                copyFixedString(slot.name, heapName);
                resetSegmentFlags(slot);
                slot.activeUsers.store(0U, std::memory_order_release);
                slot.control.store(&control, std::memory_order_release);
                slot.state.store(RegistrySlotActive, std::memory_order_release);
                return FaultAddressResolution::AlreadyMappedCommittedRange;
            }
        }
        return FaultAddressResolution::RegistryFull;
    }

    /// \brief Implements noteFaultMappedSegment.
    void noteFaultMappedSegment(const HeapControlBlock& control, const std::size_t segmentIndex) noexcept
    {
        if (segmentIndex >= MaxHeapSegmentCount)
        {
            return;
        }
        for (RegisteredHeap& slot : gRegistry)
        {
            if (activeControlMatches(slot, control))
            {
                slot.externallyMapped[segmentIndex].store(1U, std::memory_order_release);
                return;
            }
        }
    }

    /// \brief Implements unregisterFaultMappedHeap.
    void unregisterFaultMappedHeap(const HeapControlBlock& control) noexcept
    {
        for (RegisteredHeap& slot : gRegistry)
        {
            HeapControlBlock* const registeredControl = slot.control.load(std::memory_order_acquire);
            if (registeredControl != &control)
            {
                continue;
            }
            std::uint32_t expected = RegistrySlotActive;
            if (!slot.state.compare_exchange_strong(expected, RegistrySlotUnregistering, std::memory_order_acq_rel,
                                                    std::memory_order_acquire))
            {
                continue;
            }
            waitForSlotUsersToDrain(slot);
            slot.control.store(nullptr, std::memory_order_release);
            slot.name.fill('\0');
            resetSegmentFlags(slot);
            for (os::RawSharedMemoryMapping& mapping : slot.lazyMappings)
            {
                os::unmapSharedMemoryNoThrow(mapping);
            }
            slot.state.store(RegistrySlotFree, std::memory_order_release);
            return;
        }
    }

    /// \brief Implements probeFaultAddress.
    FaultAddressResolution probeFaultAddress(const void* const address) noexcept
    {
        return probeRegisteredHeap(address, false).resolution;
    }

    /// \brief Implements resolveFaultAddress.
    FaultAddressResolution resolveFaultAddress(void* const address) noexcept
    {
        RegistryProbe probe = probeRegisteredHeap(address, true);
        if ((probe.resolution != FaultAddressResolution::MappedCommittedRange) || (probe.slot == nullptr))
        {
            return probe.resolution;
        }
        RegisteredHeap& slot = *probe.slot;
        const std::size_t index = probe.segmentIndex;
        HeapControlBlock* const control = slot.control.load(std::memory_order_acquire);
        if (control == nullptr)
        {
            releaseSlot(slot);
            return FaultAddressResolution::MappingFailed;
        }
        const FaultAddressResolution claim = claimSegmentMapping(slot, index);
        if (claim != FaultAddressResolution::MappedCommittedRange)
        {
            releaseSlot(slot);
            return claim;
        }

        const SegmentRecord& record = control->segments[index];
        const std::uintptr_t base = static_cast<std::uintptr_t>(control->fixedBaseAddress);
        const std::size_t segmentBytes = static_cast<std::size_t>(control->segmentBytes);
        if ((segmentBytes != 0U) && (index > (std::numeric_limits<std::uintptr_t>::max() - base) / segmentBytes))
        {
            slot.lazyState[index].store(SegmentMappingUnmapped, std::memory_order_release);
            releaseSlot(slot);
            return FaultAddressResolution::MappingFailed;
        }
        void* const requestedAddress = mpcabi::detail::pointerFromAddress<void>(base + (index * segmentBytes));
        os::RawSharedMemoryMapping mapping =
            os::mapSharedMemoryAtNoThrow(segmentNameFromId(slot.name, record.objectId).c_str(),
                                         static_cast<std::size_t>(record.bytes), requestedAddress);
        if (mapping.data == nullptr)
        {
            slot.lazyState[index].store(SegmentMappingUnmapped, std::memory_order_release);
            releaseSlot(slot);
            return FaultAddressResolution::MappingFailed;
        }
        slot.lazyMappings[index] = mapping;
        slot.lazyState[index].store(SegmentMappingMapped, std::memory_order_release);
        releaseSlot(slot);
        return FaultAddressResolution::MappedCommittedRange;
    }

    /// \brief Implements snapshotFaultMappedHeapWindows.
    std::size_t snapshotFaultMappedHeapWindows(FaultMappedHeapWindow* const windows,
                                               const std::size_t capacity) noexcept
    {
        if ((windows == nullptr) || (capacity == 0U))
        {
            return 0U;
        }
        std::size_t count = 0U;
        for (RegisteredHeap& slot : gRegistry)
        {
            if (count >= capacity)
            {
                continue;
            }
            if (!acquireActiveSlot(slot))
            {
                continue;
            }
            HeapControlBlock* const control = slot.control.load(std::memory_order_acquire);
            if ((control == nullptr) || (control->magic.load(std::memory_order_acquire) != HeapControlMagic))
            {
                releaseSlot(slot);
                continue;
            }
            windows[count] = FaultMappedHeapWindow{
                mpcabi::detail::pointerFromAddress<void>(static_cast<std::uintptr_t>(control->fixedBaseAddress)),
                static_cast<std::size_t>(control->reservedBytes), static_cast<std::size_t>(control->segmentBytes),
                static_cast<std::size_t>(control->maxSegments),
                static_cast<std::size_t>(control->segmentCount.load(std::memory_order_acquire))};
            releaseSlot(slot);
            ++count;
        }
        return count;
    }

    /// \brief Implements registeredFaultMappedHeapCount.
    std::size_t registeredFaultMappedHeapCount() noexcept
    {
        std::size_t count = 0U;
        for (const RegisteredHeap& slot : gRegistry)
        {
            if (slot.state.load(std::memory_order_acquire) == RegistrySlotActive)
            {
                ++count;
            }
        }
        return count;
    }

} // namespace mpcabi::heap
