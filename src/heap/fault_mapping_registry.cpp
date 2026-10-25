// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The registry of open heaps: one slot per heap open in this process and one entry per segment of that heap. A
// segment entry's state is the claim that makes the registry the only mapper of the segment; the fault path finds a
// slot by address and maps without a lock and without allocating.

#include "../os/error_platform.hpp"
#include "../os/fault_backend.hpp"
#include "../os/virtual_memory_platform.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/detail/static_string.hpp>
#include <mpcabi/heap/detail/fault_registry.hpp>
#include <mpcabi/heap/detail/shared_structs.hpp>
#include <mpcabi/heap/error.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <mpcabi/heap/limits.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <new>
#include <string>
#include <type_traits>

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#endif

namespace mpcabi::heap::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// One segment of a registered heap, as this process sees it.
    struct SegmentEntry final
    {
        /// SegmentUnmapped, SegmentInProgress (one mapper holds the claim) or SegmentMapped.
        std::atomic<std::uint32_t> state;

        /// The view while SegmentMapped. The claim holder writes it before it publishes SegmentMapped.
        os::RawSharedMemoryMapping mapping;

        /// Windows: the section handle that forgetForTest kept, closed once the segment is mapped again. Null on
        /// POSIX.
        void* retainedSection;
    };

    /// One registered heap.
    struct RegistrySlot final
    {
        /// SlotFree, SlotInitializing, SlotActive or SlotUnregistering.
        std::atomic<std::uint32_t> state;

        /// Probes and resolvers inside the slot; ending a registration waits until it is zero. Only readers change it.
        std::atomic<std::uint32_t> activeUsers;

        /// MaxHeapSegmentCount entries, allocated when the slot is first used and never freed.
        std::atomic<SegmentEntry*> segments;

        // Written while SlotInitializing, read-only until the slot is free again.
        HeapGeometry geometry;
        HeapControlBlock* control;
        std::array<char, MaxHeapNameBytes> name;
        os::ObjectNamespace objectNamespace;
        bool owner;

        /// Owner: segments 0 .. createdCount - 1 were created by this process, which removes their names. Changed
        /// only by the heap lock holder (adoptCreated).
        std::size_t createdCount;
    };

    namespace
    {
        constexpr std::uint32_t SlotFree = 0U;
        constexpr std::uint32_t SlotInitializing = 1U;
        constexpr std::uint32_t SlotActive = 2U;
        constexpr std::uint32_t SlotUnregistering = 3U;

        constexpr std::uint32_t SegmentUnmapped = 0U;
        constexpr std::uint32_t SegmentInProgress = 1U;
        constexpr std::uint32_t SegmentMapped = 2U;

        /// A waiter checks a claim this many times before it yields the processor between checks.
        constexpr std::size_t ClaimSpinCount = 64U;

#if defined(_WIN32)
        constexpr int InvalidArgumentError = static_cast<int>(ERROR_INVALID_PARAMETER);
        constexpr int NameTooLongError = static_cast<int>(ERROR_INVALID_NAME);
#else
        constexpr int InvalidArgumentError = EINVAL;
        constexpr int NameTooLongError = ENAMETOOLONG;
#endif

        /// Segment object name, "<heap>.heap.segment.<index>".
        using SegmentName = mpcabi::detail::StaticString<os::MaxSharedObjectNameBytes>;

        /// Process-local and immortal: a fault handler may read it at any time.
        std::array<RegistrySlot, MaxFaultMappedHeaps> gRegistry{};
        static_assert(std::is_trivially_destructible<RegistrySlot>::value,
                      "the heap registry must outlive every static destructor");

        void yieldProcessor() noexcept
        {
#if defined(_WIN32)
            static_cast<void>(::SwitchToThread());
#else
            // Not std::this_thread::yield: a signal handler may wait here.
            static_cast<void>(::sched_yield());
#endif
        }

        /// One step of a wait for a claim to end: spins first, then yields.
        void waitStep(std::size_t& spins) noexcept
        {
            if (spins < ClaimSpinCount)
            {
                ++spins;
                std::atomic_signal_fence(std::memory_order_seq_cst);
                return;
            }
            yieldProcessor();
        }

        bool containsAddress(const std::uintptr_t address, const std::uintptr_t base, const std::size_t bytes) noexcept
        {
            return (address >= base) && ((address - base) < bytes);
        }

        /// Counts the caller as a reader of an active slot. The count comes first and the state is checked again
        /// after it, both sequentially consistent, as is the state change and the drain of ending a registration:
        /// either this reader sees the change or the drain sees this reader.
        bool enterSlot(RegistrySlot& slot) noexcept
        {
            if (slot.state.load(std::memory_order_seq_cst) != SlotActive)
            {
                return false;
            }
            const std::uint32_t previous = slot.activeUsers.fetch_add(1U, std::memory_order_seq_cst);
            if (previous == std::numeric_limits<std::uint32_t>::max())
            {
                slot.activeUsers.fetch_sub(1U, std::memory_order_seq_cst);
                return false;
            }
            if (slot.state.load(std::memory_order_seq_cst) != SlotActive)
            {
                slot.activeUsers.fetch_sub(1U, std::memory_order_seq_cst);
                return false;
            }
            return true;
        }

        void leaveSlot(RegistrySlot& slot) noexcept
        {
            slot.activeUsers.fetch_sub(1U, std::memory_order_seq_cst);
        }

        void drainSlot(const RegistrySlot& slot) noexcept
        {
            std::size_t spins = 0U;
            while (slot.activeUsers.load(std::memory_order_seq_cst) != 0U)
            {
                waitStep(spins);
            }
        }

        SegmentEntry& entryOf(const RegistrySlot& slot, const std::size_t index) noexcept
        {
            return slot.segments.load(std::memory_order_acquire)[index];
        }

        /// True when segment `index` lies wholly inside the window.
        bool segmentInWindow(const HeapGeometry& geometry, const std::size_t index) noexcept
        {
            if ((index >= geometry.maxSegments) ||
                (index > (std::numeric_limits<std::size_t>::max() / geometry.segmentBytes)))
            {
                return false;
            }
            const std::size_t offset = index * geometry.segmentBytes;
            return (offset <= geometry.reservedBytes) && ((geometry.reservedBytes - offset) >= geometry.segmentBytes);
        }

        /// Start of segment `index`, which segmentInWindow accepted.
        void* segmentStart(const HeapGeometry& geometry, const std::size_t index) noexcept
        {
            return mpcabi::detail::pointerFromAddress<void>(geometry.base + (index * geometry.segmentBytes));
        }

        /// Checks the shared record of segment `index` against the geometry. Each field is read once, so the values
        /// checked are the values the caller acts on. Mapped means the record is valid.
        SegmentMapping checkRecord(const RegistrySlot& slot, const std::size_t index) noexcept
        {
            const SegmentRecord& record = slot.control->segments[index];
            const bool active = record.active.load(std::memory_order_acquire) != 0U;
            const bool committed = record.committed.load(std::memory_order_acquire) != 0U;
            if ((!active) || (!committed))
            {
                return SegmentMapping::NotCommitted;
            }
            const std::uint32_t recordIndex = record.index;
            const std::uint32_t objectId = record.objectId;
            const std::uint64_t bytes = record.bytes;
            if ((static_cast<std::size_t>(recordIndex) != index) || (static_cast<std::size_t>(objectId) != index) ||
                (bytes != static_cast<std::uint64_t>(slot.geometry.segmentBytes)))
            {
                return SegmentMapping::Corrupt;
            }
            return SegmentMapping::Mapped;
        }

        SegmentName segmentName(const RegistrySlot& slot, const std::size_t index) noexcept
        {
            SegmentName name{};
            name.append(slot.name.data());
            name.append(".heap.segment.");
            name.appendUnsigned(static_cast<std::uint64_t>(index));
            return name;
        }

        /// Closes a section handle kept by forgetForTest (Windows; never set on POSIX).
        void closeSection(void* const section) noexcept
        {
            os::RawSharedMemoryMapping handle{nullptr, 0U, section, 0, false};
            os::unmapSharedMemoryNoThrow(handle, os::RangeAfterUnmap::Reserve);
        }

        /// Claims an unmapped entry; false when it is mapped. Waits while another mapper holds the claim: every
        /// mapper ends it, with SegmentMapped or, after a failure, SegmentUnmapped, which the next waiter claims.
        bool claimUnmapped(SegmentEntry& entry) noexcept
        {
            std::size_t spins = 0U;
            for (;;)
            {
                std::uint32_t state = entry.state.load(std::memory_order_acquire);
                if (state == SegmentMapped)
                {
                    return false;
                }
                if (state == SegmentUnmapped)
                {
                    if (entry.state.compare_exchange_weak(state, SegmentInProgress, std::memory_order_acq_rel,
                                                          std::memory_order_acquire))
                    {
                        return true;
                    }
                    continue;
                }
                waitStep(spins);
            }
        }

        /// Claims a mapped entry, for forgetForTest; false when it is unmapped.
        bool claimMapped(SegmentEntry& entry) noexcept
        {
            std::size_t spins = 0U;
            for (;;)
            {
                std::uint32_t state = entry.state.load(std::memory_order_acquire);
                if (state == SegmentUnmapped)
                {
                    return false;
                }
                if (state == SegmentMapped)
                {
                    if (entry.state.compare_exchange_weak(state, SegmentInProgress, std::memory_order_acq_rel,
                                                          std::memory_order_acquire))
                    {
                        return true;
                    }
                    continue;
                }
                waitStep(spins);
            }
        }

        void waitWhileInProgress(const SegmentEntry& entry) noexcept
        {
            std::size_t spins = 0U;
            while (entry.state.load(std::memory_order_acquire) == SegmentInProgress)
            {
                waitStep(spins);
            }
        }

        /// Maps the segment of a claimed entry and records the view, keeping the claim. False with `error` set when
        /// the segment cannot be mapped; the range is then a reservation of the window again.
        bool mapClaimedView(const RegistrySlot& slot, SegmentEntry& entry, const std::size_t index, int& error) noexcept
        {
            const HeapGeometry& geometry = slot.geometry;
            void* const address = segmentStart(geometry, index);
            const SegmentName name = segmentName(slot, index);
            if (name.truncated())
            {
                error = NameTooLongError;
                return false;
            }
            // A retained Windows section keeps the segment alive, so opening it by name works; the new handle
            // replaces it.
            const os::RawSharedMemoryMapping mapping =
                os::mapSharedMemoryAtNoThrow(name.c_str(), slot.objectNamespace, geometry.segmentBytes, address);
            if (mapping.data == nullptr)
            {
                error = mapping.error;
                // When the MAP_FIXED itself failed, the range is a fresh inaccessible reservation, which userfaultfd
                // does not serve until it is registered again (registering an untouched range changes nothing). If
                // that fails, the range stays inaccessible: a touch faults, never reads zeros.
                static_cast<void>(reattachFaultRange(address, geometry.segmentBytes));
                return false;
            }
            if (entry.retainedSection != nullptr)
            {
                closeSection(entry.retainedSection);
                entry.retainedSection = nullptr;
            }
            entry.mapping = mapping;
            return true;
        }

        /// Maps the segment of a claimed entry and ends the claim.
        SegmentMapping mapClaimed(const RegistrySlot& slot, SegmentEntry& entry, const std::size_t index,
                                  int& error) noexcept
        {
            if (!mapClaimedView(slot, entry, index, error))
            {
                entry.state.store(SegmentUnmapped, std::memory_order_release);
                return SegmentMapping::Failed;
            }
            entry.state.store(SegmentMapped, std::memory_order_release);
            return SegmentMapping::Mapped;
        }

        /// Maps segment `index` of a slot unless it is mapped. `blockSignals` is false on the fault path only.
        SegmentMapping mapSegment(const RegistrySlot& slot, const std::size_t index, int& error,
                                  const bool blockSignals) noexcept
        {
            error = 0;
            if (!segmentInWindow(slot.geometry, index))
            {
                return SegmentMapping::OutOfWindow;
            }
            const SegmentMapping record = checkRecord(slot, index);
            if (record != SegmentMapping::Mapped)
            {
                return record;
            }
            SegmentEntry& entry = entryOf(slot, index);
            if (entry.state.load(std::memory_order_acquire) == SegmentMapped)
            {
                return SegmentMapping::AlreadyMapped;
            }
            if (blockSignals)
            {
                const AsyncSignalBlock signals{};
                if (!claimUnmapped(entry))
                {
                    return SegmentMapping::AlreadyMapped;
                }
                return mapClaimed(slot, entry, index, error);
            }
            if (!claimUnmapped(entry))
            {
                return SegmentMapping::AlreadyMapped;
            }
            return mapClaimed(slot, entry, index, error);
        }

        /// Finds the active slot whose window holds `address` and enters it; null when none does.
        RegistrySlot* enterSlotHolding(const std::uintptr_t address) noexcept
        {
            for (RegistrySlot& slot : gRegistry)
            {
                if (!enterSlot(slot))
                {
                    continue;
                }
                if (containsAddress(address, slot.geometry.base, slot.geometry.reservedBytes))
                {
                    return &slot;
                }
                leaveSlot(slot);
            }
            return nullptr;
        }

        /// The slot's segment table, allocated on the slot's first use. Null when memory ran out.
        SegmentEntry* slotSegments(RegistrySlot& slot) noexcept
        {
            SegmentEntry* segments = slot.segments.load(std::memory_order_acquire);
            if (segments == nullptr)
            {
                segments = new (std::nothrow) SegmentEntry[MaxHeapSegmentCount]{};
                if (segments != nullptr)
                {
                    slot.segments.store(segments, std::memory_order_release);
                }
            }
            return segments;
        }

        /// Copies a heap name into a slot; false when it does not fit.
        bool copyName(std::array<char, MaxHeapNameBytes>& target, const char* const source) noexcept
        {
            target.fill('\0');
            const std::size_t length = std::strlen(source);
            if (length >= target.size())
            {
                return false;
            }
            std::memcpy(target.data(), source, length);
            return true;
        }
    } // namespace

    mpcabi::detail::StaticString<128U> systemErrorText(const int code) noexcept
    {
        mpcabi::detail::StaticString<128U> text{};
#if defined(_WIN32)
        text.append("error ");
        text.appendUnsigned(static_cast<std::uint64_t>(static_cast<DWORD>(code)));
#else
        text.append(std::strerror(code));
#endif
        return text;
    }

    FaultBackendReference::FaultBackendReference() noexcept : held_{false} {}

    FaultBackendReference::~FaultBackendReference() noexcept
    {
        if (held_)
        {
            releaseFaultBackend();
        }
    }

    FaultBackendReference::FaultBackendReference(FaultBackendReference&& other) noexcept : held_{other.held_}
    {
        other.held_ = false;
    }

    FaultBackendReference& FaultBackendReference::operator=(FaultBackendReference&& other) noexcept
    {
        if (this != &other)
        {
            if (held_)
            {
                releaseFaultBackend();
            }
            held_ = other.held_;
            other.held_ = false;
        }
        return *this;
    }

    FaultBackendReference FaultBackendReference::acquire()
    {
        FaultBackendReference reference{};
        int error = 0;
        if (acquireFaultBackend(error))
        {
            reference.held_ = true;
            return reference;
        }
        const std::string reason = (error == LockedFutureMappingsError)
                                       ? std::string{"mlockall(MCL_FUTURE) is in effect, so every mapping is populated "
                                                     "when it is made and no page fault would reach the backend"}
                                       : std::string{systemErrorText(error).c_str()};
        const std::string message =
            std::string{"fault mapping backend "} + faultBackendName() + " unavailable: " + reason;
        throw HeapError{mpcabi::detail::LastErrorCode::OsError, message.c_str()};
    }

#if !defined(_WIN32)
    void asynchronousSignals(sigset_t& signals) noexcept
    {
        static_cast<void>(::sigfillset(&signals));
        for (const int signalNumber : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGSYS})
        {
            static_cast<void>(::sigdelset(&signals, signalNumber));
        }
    }
#endif

    AsyncSignalBlock::AsyncSignalBlock() noexcept
    {
#if !defined(_WIN32)
        sigset_t blocked;
        asynchronousSignals(blocked);
        active_ = ::pthread_sigmask(SIG_BLOCK, &blocked, &previous_) == 0;
#endif
    }

    AsyncSignalBlock::~AsyncSignalBlock() noexcept
    {
#if !defined(_WIN32)
        if (active_)
        {
            static_cast<void>(::pthread_sigmask(SIG_SETMASK, &previous_, nullptr));
        }
#endif
    }

    HeapRegistration::HeapRegistration() noexcept : slot_{nullptr} {}

    HeapRegistration::HeapRegistration(RegistrySlot* const slot) noexcept : slot_{slot} {}

    HeapRegistration::~HeapRegistration() noexcept
    {
        reset();
    }

    HeapRegistration::HeapRegistration(HeapRegistration&& other) noexcept : slot_{other.slot_}
    {
        other.slot_ = nullptr;
    }

    HeapRegistration& HeapRegistration::operator=(HeapRegistration&& other) noexcept
    {
        if (this != &other)
        {
            reset();
            slot_ = other.slot_;
            other.slot_ = nullptr;
        }
        return *this;
    }

    HeapRegistration HeapRegistration::create(const char* const heapName, HeapControlBlock& control,
                                              const HeapGeometry& geometry, const os::ObjectNamespace objectNamespace,
                                              const bool owner)
    {
        for (RegistrySlot& slot : gRegistry)
        {
            std::uint32_t expected = SlotFree;
            if (!slot.state.compare_exchange_strong(expected, SlotInitializing, std::memory_order_seq_cst))
            {
                continue;
            }
            SegmentEntry* const segments = slotSegments(slot);
            if (segments == nullptr)
            {
                slot.state.store(SlotFree, std::memory_order_seq_cst);
                throw HeapError{mpcabi::detail::LastErrorCode::Exhausted, "out of memory for the shared heap registry"};
            }
            if ((heapName == nullptr) || (!copyName(slot.name, heapName)))
            {
                slot.state.store(SlotFree, std::memory_order_seq_cst);
                throw HeapError{mpcabi::detail::LastErrorCode::InvalidArgument,
                                "shared heap name is too long for the registry"};
            }
            for (std::size_t index = 0U; index < MaxHeapSegmentCount; ++index)
            {
                segments[index].state.store(SegmentUnmapped, std::memory_order_relaxed);
                segments[index].mapping = os::RawSharedMemoryMapping{nullptr, 0U, nullptr, 0, false};
                segments[index].retainedSection = nullptr;
            }
            slot.geometry = geometry;
            slot.control = &control;
            slot.objectNamespace = objectNamespace;
            slot.owner = owner;
            slot.createdCount = 0U;
            int error = 0;
            if (!attachFaultWindow(mpcabi::detail::pointerFromAddress<void>(geometry.base), geometry.reservedBytes,
                                   error))
            {
                slot.state.store(SlotFree, std::memory_order_seq_cst);
                const std::string message = std::string{"fault mapping backend "} + faultBackendName() +
                                            " cannot serve the shared heap window: " + systemErrorText(error).c_str();
                // Strict overcommit charges the window when userfaultfd makes it read-write.
                throw HeapError{(os::classifySystemError(error) == os::ErrorKind::Exhausted)
                                    ? mpcabi::detail::LastErrorCode::Exhausted
                                    : mpcabi::detail::LastErrorCode::OsError,
                                message.c_str()};
            }
            // activeUsers is never stored: a reader of the slot's previous registration may still add and remove its
            // count until it sees that the slot changed.
            slot.state.store(SlotActive, std::memory_order_seq_cst);
            return HeapRegistration{&slot};
        }
        const std::string message = "MPCABI_MAX_FAULT_MAPPED_HEAPS (" + std::to_string(MaxFaultMappedHeaps) +
                                    ") shared heaps are already open in this process";
        throw HeapError{mpcabi::detail::LastErrorCode::Exhausted, message.c_str()};
    }

    void HeapRegistration::reset() noexcept
    {
        RegistrySlot* const slot = slot_;
        if (slot == nullptr)
        {
            return;
        }
        slot_ = nullptr;
        std::uint32_t expected = SlotActive;
        static_cast<void>(slot->state.compare_exchange_strong(expected, SlotUnregistering, std::memory_order_seq_cst));
        drainSlot(*slot);
        const HeapGeometry& geometry = slot->geometry;
        // Before the views go: a touch from now on faults instead of reading a private page.
        detachFaultWindow(mpcabi::detail::pointerFromAddress<void>(geometry.base), geometry.reservedBytes);
        SegmentEntry* const segments = slot->segments.load(std::memory_order_acquire);
        for (std::size_t index = 0U; index < geometry.maxSegments; ++index)
        {
            SegmentEntry& entry = segments[index];
            waitWhileInProgress(entry);
            if (entry.state.load(std::memory_order_acquire) == SegmentMapped)
            {
                os::unmapSharedMemoryNoThrow(entry.mapping, os::RangeAfterUnmap::NoAccess);
            }
            if (entry.retainedSection != nullptr)
            {
                closeSection(entry.retainedSection);
                entry.retainedSection = nullptr;
            }
            entry.state.store(SegmentUnmapped, std::memory_order_release);
        }
        if (slot->owner)
        {
            for (std::size_t index = 0U; index < slot->createdCount; ++index)
            {
                static_cast<void>(os::unlinkSharedMemory(segmentName(*slot, index).c_str()));
            }
        }
        slot->state.store(SlotFree, std::memory_order_seq_cst);
    }

    SegmentMapping HeapRegistration::ensureMapped(const std::size_t index, int& error) noexcept
    {
        if (slot_ == nullptr)
        {
            error = InvalidArgumentError;
            return SegmentMapping::Failed;
        }
        return mapSegment(*slot_, index, error, true);
    }

    bool HeapRegistration::isMapped(const std::size_t index) const noexcept
    {
        return (slot_ != nullptr) && (index < slot_->geometry.maxSegments) &&
               (entryOf(*slot_, index).state.load(std::memory_order_acquire) == SegmentMapped);
    }

    bool HeapRegistration::claimForCreate(const std::size_t index) noexcept
    {
        return (slot_ != nullptr) && segmentInWindow(slot_->geometry, index) && claimUnmapped(entryOf(*slot_, index));
    }

    void HeapRegistration::adoptCreated(const std::size_t index, const os::RawSharedMemoryMapping mapping) noexcept
    {
        SegmentEntry& entry = entryOf(*slot_, index);
        entry.mapping = mapping;
        if (slot_->createdCount <= index)
        {
            slot_->createdCount = index + 1U;
        }
        entry.state.store(SegmentMapped, std::memory_order_release);
    }

    void HeapRegistration::abandonCreate(const std::size_t index) noexcept
    {
        const HeapGeometry& geometry = slot_->geometry;
        // The failed creation gave the range back as a fresh inaccessible reservation, which userfaultfd does not
        // serve until it is registered again; if that fails, a touch faults.
        static_cast<void>(reattachFaultRange(segmentStart(geometry, index), geometry.segmentBytes));
        entryOf(*slot_, index).state.store(SegmentUnmapped, std::memory_order_release);
    }

    bool HeapRegistration::forgetForTest(const std::size_t index) noexcept
    {
        if ((slot_ == nullptr) || (!segmentInWindow(slot_->geometry, index)))
        {
            return false;
        }
        const AsyncSignalBlock signals{};
        SegmentEntry& entry = entryOf(*slot_, index);
        if (!claimMapped(entry))
        {
            return false;
        }
        void* const section = entry.mapping.mappingHandle;
        os::unmapViewNoThrow(entry.mapping, os::RangeAfterUnmap::Reserve);
        entry.mapping.mappingHandle = nullptr;
        entry.retainedSection = section;
        // The range is inaccessible until the backend serves it again; if that fails, a touch faults.
        static_cast<void>(reattachFaultRange(segmentStart(slot_->geometry, index), slot_->geometry.segmentBytes));
        entry.state.store(SegmentUnmapped, std::memory_order_release);
        return true;
    }

    bool HeapRegistration::destroyForTest(const std::size_t index) noexcept
    {
        if (!forgetForTest(index))
        {
            return false;
        }
        SegmentEntry& entry = entryOf(*slot_, index);
        if (entry.retainedSection != nullptr)
        {
            closeSection(entry.retainedSection);
            entry.retainedSection = nullptr;
        }
        static_cast<void>(os::unlinkSharedMemory(segmentName(*slot_, index).c_str()));
        return true;
    }

    FaultAddressResolution probeFaultAddress(const void* const address) noexcept
    {
        const std::uintptr_t target = mpcabi::detail::addressFromPointer(address);
        RegistrySlot* const slot = enterSlotHolding(target);
        if (slot == nullptr)
        {
            return FaultAddressResolution::NotInRegisteredHeap;
        }
        const std::size_t index = (target - slot->geometry.base) / slot->geometry.segmentBytes;
        FaultAddressResolution result = FaultAddressResolution::NotCommitted;
        if (segmentInWindow(slot->geometry, index))
        {
            const SegmentMapping record = checkRecord(*slot, index);
            if (record == SegmentMapping::Corrupt)
            {
                result = FaultAddressResolution::Corrupt;
            }
            else if (record == SegmentMapping::Mapped)
            {
                result = (entryOf(*slot, index).state.load(std::memory_order_acquire) == SegmentMapped)
                             ? FaultAddressResolution::AlreadyMapped
                             : FaultAddressResolution::NotMapped;
            }
        }
        leaveSlot(*slot);
        return result;
    }

    FaultAddressResolution resolveFaultAddress(void* const address) noexcept
    {
        const std::uintptr_t target = mpcabi::detail::addressFromPointer(address);
        RegistrySlot* const slot = enterSlotHolding(target);
        if (slot == nullptr)
        {
            return FaultAddressResolution::NotInRegisteredHeap;
        }
        const std::size_t index = (target - slot->geometry.base) / slot->geometry.segmentBytes;
        int error = 0;
        const SegmentMapping mapping = mapSegment(*slot, index, error, false);
        leaveSlot(*slot);
        switch (mapping)
        {
        case SegmentMapping::Mapped:
            return FaultAddressResolution::Mapped;
        case SegmentMapping::AlreadyMapped:
            return FaultAddressResolution::AlreadyMapped;
        case SegmentMapping::NotCommitted:
        case SegmentMapping::OutOfWindow:
            return FaultAddressResolution::NotCommitted;
        case SegmentMapping::Corrupt:
            return FaultAddressResolution::Corrupt;
        case SegmentMapping::Failed:
            break;
        }
        return FaultAddressResolution::Failed;
    }

#if !defined(_WIN32)
    bool blockUnresolvedFault(void* const address, const std::size_t pageBytes) noexcept
    {
        const std::uintptr_t target = mpcabi::detail::addressFromPointer(address);
        RegistrySlot* const slot = enterSlotHolding(target);
        if (slot == nullptr)
        {
            // The window ended its registration: it is inaccessible already, or is made so before it is unregistered.
            return true;
        }
        const HeapGeometry& geometry = slot->geometry;
        void* const page = mpcabi::detail::pointerFromAddress<void>(target - (target % pageBytes));
        const std::size_t index = (target - geometry.base) / geometry.segmentBytes;
        bool placed = true;
        if (!segmentInWindow(geometry, index))
        {
            // The end of a window that holds no whole segment: nothing is ever mapped there, so no claim guards it.
            placed = os::restoreReservation(page, pageBytes, PROT_NONE);
        }
        else
        {
            SegmentEntry& entry = entryOf(*slot, index);
            // A segment mapped since the fault was resolved is left alone: the woken thread finds its view.
            if (claimUnmapped(entry))
            {
                // Under the claim nothing maps the segment, so the page never lands inside a view. The owner may have
                // committed the segment since: it is then mapped instead, and the page placed only if that fails.
                int error = 0;
                if ((checkRecord(*slot, index) == SegmentMapping::Mapped) && mapClaimedView(*slot, entry, index, error))
                {
                    entry.state.store(SegmentMapped, std::memory_order_release);
                }
                else
                {
                    placed = os::restoreReservation(page, pageBytes, PROT_NONE);
                    entry.state.store(SegmentUnmapped, std::memory_order_release);
                }
            }
        }
        leaveSlot(*slot);
        return placed;
    }
#endif

    std::size_t registeredFaultMappedHeapCount() noexcept
    {
        std::size_t count = 0U;
        for (const RegistrySlot& slot : gRegistry)
        {
            if (slot.state.load(std::memory_order_seq_cst) == SlotActive)
            {
                ++count;
            }
        }
        return count;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap::detail

namespace mpcabi::heap
{
    MPCABI_BEGIN_NAMESPACE

    FaultMappingGuard::FaultMappingGuard() noexcept : token_{nullptr}
    {
        int error = 0;
        if (detail::acquireFaultBackend(error))
        {
            token_ = mpcabi::detail::nonDereferenceableSentinel();
        }
    }

    FaultMappingGuard::~FaultMappingGuard() noexcept
    {
        if (token_ != nullptr)
        {
            detail::releaseFaultBackend();
            token_ = nullptr;
        }
    }

    FaultMappingGuard::FaultMappingGuard(FaultMappingGuard&& other) noexcept : token_{other.token_}
    {
        other.token_ = nullptr;
    }

    FaultMappingGuard& FaultMappingGuard::operator=(FaultMappingGuard&& other) noexcept
    {
        if (this != &other)
        {
            if (token_ != nullptr)
            {
                detail::releaseFaultBackend();
            }
            token_ = other.token_;
            other.token_ = nullptr;
        }
        return *this;
    }

    bool FaultMappingGuard::installed() const noexcept
    {
        return token_ != nullptr;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap
