// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The heap's shared layout: payload alignment, the control header an opener checks before it reserves anything, and
// the validation of allocator metadata.

#include "support/heap_addresses.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <gtest/gtest.h>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/heap/allocator.hpp>
#include <mpcabi/heap/detail/fault_registry.hpp>
#include <mpcabi/heap/detail/layout_access.hpp>
#include <mpcabi/heap/detail/shared_structs.hpp>
#include <mpcabi/heap/detail/testing.hpp>
#include <mpcabi/heap/error.hpp>
#include <mpcabi/heap/limits.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <string>
#include <vector>

namespace
{
    using mpcabi::detail::LastErrorCode;
    using mpcabi::heap::detail::BlockHeader;
    using mpcabi::heap::detail::HeapControlBlock;
    using mpcabi::heap::detail::HeapTestAccess;
    using mpcabi::heap::detail::registeredFaultMappedHeapCount;
    using mpcabi::heap::detail::SegmentHeader;

    /// Segment size of the heaps here.
    constexpr std::size_t SegmentBytes = 16384U;

    /// More than half the payload of a segment, so each allocation of this size starts a new segment.
    constexpr std::size_t SegmentFillBytes = 10000U;

    /// Returns a heap name that is stable for one test process.
    std::string heapName(const std::string& suffix)
    {
        static const std::string testRunId = std::to_string(
            static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
            1000000000ULL);
        return "mpcabi.test.heap.layout." + suffix + "." + testRunId;
    }

    bool isAligned(const void* const pointer) noexcept
    {
        return (mpcabi::detail::addressFromPointer(pointer) % mpcabi::heap::DefaultAlignment) == 0U;
    }

    /// A type that needs 16-byte alignment, like a 128-bit vector register.
    struct alignas(16) Vector4 final
    {
        std::array<float, 4U> values;
    };

    /// How a ClientHeap open in the owner's process ended. An open that got as far as reserving its window finds the
    /// owner's window at the base (AddressConflict), so another HeapError shows that the open failed before it
    /// reserved.
    enum class OpenOutcome : std::uint8_t
    {
        Opened,
        HeapError,
        AddressConflict,
        OtherError
    };

    struct OpenResult final
    {
        OpenOutcome outcome;
        mpcabi::detail::LastErrorCode code;
        std::string message;
    };

    OpenResult openClient(const std::string& name)
    {
        try
        {
            const mpcabi::heap::ClientHeap client{name};
        }
        catch (const mpcabi::heap::HeapError& error)
        {
            return OpenResult{mpcabi::test::isWindowConflict(error) ? OpenOutcome::AddressConflict
                                                                    : OpenOutcome::HeapError,
                              error.code(), error.what()};
        }
        catch (const std::exception& error)
        {
            return OpenResult{OpenOutcome::OtherError, mpcabi::detail::LastErrorCode::RuntimeError, error.what()};
        }
        return OpenResult{OpenOutcome::Opened, mpcabi::detail::LastErrorCode::RuntimeError, std::string{}};
    }

    /// True when a ClientHeap of `name` fails with ProtocolMismatch and exactly `message` before it reserves anything.
    bool openRefusedWith(const std::string& name, const std::string& message)
    {
        const OpenResult result = openClient(name);
        return (result.outcome == OpenOutcome::HeapError) &&
               (result.code == mpcabi::detail::LastErrorCode::ProtocolMismatch) && (result.message == message);
    }

    /// "<field>: heap <heapValue>, this process <ownValue>", the message of a header field that differs.
    std::string mismatch(const char* const field, const std::size_t heapValue, const std::size_t ownValue)
    {
        return std::string{field} + ": heap " + std::to_string(heapValue) + ", this process " +
               std::to_string(ownValue);
    }
} // namespace

TEST(SharedHeapLayout, PayloadsAre16ByteAligned)
{
    EXPECT_EQ(mpcabi::heap::DefaultAlignment, 16U);
    mpcabi::heap::ServerHeap heap{heapName("aligned"), 4U * SegmentBytes, SegmentBytes, 4U};
    const std::uintptr_t base = mpcabi::detail::addressFromPointer(heap.heap().fixedBaseAddress());

    // Sampled sizes, each block right after the previous one in segment 0.
    std::vector<std::size_t> sizes{};
    for (std::size_t bytes = 1U; bytes <= 32U; ++bytes)
    {
        sizes.push_back(bytes);
    }
    for (const std::size_t bytes : {48U, 100U, 255U, 256U, 1000U, 4000U})
    {
        sizes.push_back(bytes);
    }
    std::vector<void*> pointers{};
    for (const std::size_t bytes : sizes)
    {
        void* const pointer = heap.malloc(bytes);
        EXPECT_TRUE(pointer != nullptr);
        EXPECT_TRUE(isAligned(pointer));
        pointers.push_back(pointer);
    }
    EXPECT_EQ(heap.heap().segmentCount(), 1U);
    void* const zeroed = heap.calloc(3U, 7U);
    EXPECT_TRUE(isAligned(zeroed));
    pointers.push_back(zeroed);

    // The first payload of each new segment follows the segment header and one block header.
    for (std::size_t index = 1U; index < 4U; ++index)
    {
        void* const pointer = heap.malloc(SegmentFillBytes);
        EXPECT_EQ(heap.heap().segmentCount(), index + 1U);
        const std::uintptr_t firstPayload =
            base + (index * SegmentBytes) + mpcabi::heap::FirstBlockOffset + sizeof(mpcabi::heap::detail::BlockHeader);
        EXPECT_TRUE(mpcabi::detail::addressFromPointer(pointer) == firstPayload);
        EXPECT_TRUE(isAligned(pointer));
        pointers.push_back(pointer);
    }

    // A container of a 16-byte aligned type gets aligned storage at every reallocation.
    {
        using Allocator = mpcabi::heap::SharedHeapAllocator<Vector4>;
        std::vector<Vector4, Allocator> vectors{Allocator{heap.heap()}};
        for (std::size_t index = 0U; index < 5U; ++index)
        {
            vectors.push_back(Vector4{{1.0F, 2.0F, 3.0F, static_cast<float>(index)}});
            EXPECT_TRUE(isAligned(vectors.data()));
        }
        EXPECT_TRUE(vectors[4].values[3] == 4.0F);
    }

    for (void* const pointer : pointers)
    {
        heap.free(pointer);
    }
    EXPECT_TRUE(heap.heap().checkInvariants());
}

TEST(SharedHeapLayout, OpenNamesTheMismatchedLimit)
{
    mpcabi::heap::ServerHeap owner{heapName("mismatched_limit"), 4U * SegmentBytes, SegmentBytes, 4U};
    const std::string name = owner.heap().name();
    HeapControlBlock& control = HeapTestAccess::control(owner.heap());
    const std::size_t registeredHeaps = registeredFaultMappedHeapCount();
    // Unchanged, the header passes and the open fails only on the owner's window in this process.
    EXPECT_TRUE(openClient(name).outcome == OpenOutcome::AddressConflict);

    // Each field changed to what an older build or another configuration would write; restored before checking.
    const std::uint32_t version = control.layoutVersion.load(std::memory_order_acquire);
    control.layoutVersion.store(2U, std::memory_order_release);
    const bool versionNamed =
        openRefusedWith(name, mismatch("shared heap layout version", 2U, mpcabi::heap::HeapLayoutVersion));
    control.layoutVersion.store(version, std::memory_order_release);
    EXPECT_TRUE(versionNamed);

    const std::uint32_t capacity = control.segmentCapacity;
    const std::uint32_t otherCapacity = (mpcabi::heap::MaxHeapSegmentCount == 32U) ? 256U : 32U;
    control.segmentCapacity = otherCapacity;
    const bool capacityNamed = openRefusedWith(
        name, mismatch("MPCABI_MAX_HEAP_SEGMENT_COUNT", otherCapacity, mpcabi::heap::MaxHeapSegmentCount));
    control.segmentCapacity = capacity;
    EXPECT_TRUE(capacityNamed);

    const std::uint32_t nameBytes = control.objectNameBytes;
    const std::uint32_t otherNameBytes = (mpcabi::heap::MaxHeapNameBytes == 96U) ? 128U : 96U;
    control.objectNameBytes = otherNameBytes;
    const bool nameBytesNamed =
        openRefusedWith(name, mismatch("MPCABI_MAX_OBJECT_NAME_BYTES", otherNameBytes, mpcabi::heap::MaxHeapNameBytes));
    control.objectNameBytes = nameBytes;
    EXPECT_TRUE(nameBytesNamed);

    const std::uint32_t alignment = control.payloadAlignment;
    control.payloadAlignment = 8U;
    const bool alignmentNamed =
        openRefusedWith(name, mismatch("heap payload alignment", 8U, mpcabi::heap::DefaultAlignment));
    control.payloadAlignment = alignment;
    EXPECT_TRUE(alignmentNamed);

    const std::uint32_t controlBytes = control.controlBytes;
    control.controlBytes = controlBytes + 64U;
    const bool sizeNamed =
        openRefusedWith(name, mismatch("shared heap control block size", controlBytes + 64U, sizeof(HeapControlBlock)));
    control.controlBytes = controlBytes;
    EXPECT_TRUE(sizeNamed);

    // The refused opens registered nothing, and the owner never reads the header again.
    EXPECT_EQ(registeredFaultMappedHeapCount(), registeredHeaps);
    EXPECT_TRUE(openClient(name).outcome == OpenOutcome::AddressConflict);
    void* const pointer = owner.malloc(64U);
    EXPECT_TRUE(pointer != nullptr);
    owner.free(pointer);
    EXPECT_TRUE(owner.heap().checkInvariants());
}

TEST(SharedHeapLayout, OpenRejectsAnotherDataModel)
{
    mpcabi::heap::ServerHeap owner{heapName("data_model"), 4U * SegmentBytes, SegmentBytes, 4U};
    const std::string name = owner.heap().name();
    HeapControlBlock& control = HeapTestAccess::control(owner.heap());
    const std::size_t registeredHeaps = registeredFaultMappedHeapCount();

    // A heap that a 32-bit build created (or a 64-bit one, seen from a 32-bit build).
    const std::uint32_t pointerBytes = control.pointerBytes;
    const std::uint32_t otherPointerBytes = (sizeof(void*) == 8U) ? 4U : 8U;
    control.pointerBytes = otherPointerBytes;
    const bool refused = openRefusedWith(name, mismatch("pointer size", otherPointerBytes, sizeof(void*)));
    control.pointerBytes = pointerBytes;
    EXPECT_TRUE(refused);

    EXPECT_EQ(registeredFaultMappedHeapCount(), registeredHeaps);
    EXPECT_TRUE(openClient(name).outcome == OpenOutcome::AddressConflict);
}

TEST(SharedHeapLayout, OpenRejectsAnObjectThatIsNotAHeap)
{
    const std::string name = heapName("not_a_heap");
    // Another program's object under the heap's control name: it starts with a value that is no heap magic.
    mpcabi::os::SharedMemory foreign = mpcabi::os::SharedMemory::createNew((name + ".heap.control").c_str(), 4096U);
    const std::uint64_t foreignMagic = UINT64_C(0x0123456789ABCDEF);
    std::memcpy(foreign.data(), &foreignMagic, sizeof(foreignMagic));
    const std::size_t registeredHeaps = registeredFaultMappedHeapCount();

    // Refused at once: no heap ever holds that magic, so the open does not wait for it to change.
    const OpenResult result = openClient(name);
    EXPECT_TRUE(result.outcome == OpenOutcome::HeapError);
    EXPECT_TRUE(result.code == mpcabi::detail::LastErrorCode::ProtocolMismatch);
    EXPECT_TRUE(result.message == "shared heap control object is not an mpcabi heap: magic 0x123456789abcdef");
    EXPECT_EQ(registeredFaultMappedHeapCount(), registeredHeaps);

    // The open wrote nothing into the object.
    std::uint64_t magic = 0U;
    std::memcpy(&magic, foreign.data(), sizeof(magic));
    EXPECT_TRUE(magic == foreignMagic);

    // A zero-filled object looks like a heap whose owner has not written its header yet. Linux publishes heaps only
    // complete, so it is no heap; on Windows no initialization gate holds it, so its owner would have died.
    const std::string zeroName = heapName("zero_object");
    const mpcabi::os::SharedMemory zero =
        mpcabi::os::SharedMemory::createNew((zeroName + ".heap.control").c_str(), 4096U);
    const OpenResult zeroResult = openClient(zeroName);
#if defined(_WIN32)
    EXPECT_TRUE(zeroResult.code == mpcabi::detail::LastErrorCode::Abandoned);
#else
    EXPECT_TRUE((zeroResult.code == mpcabi::detail::LastErrorCode::ProtocolMismatch) &&
                (zeroResult.message == "shared heap control object is not an mpcabi heap: magic 0x0"));
#endif
}

namespace
{
    /// The header of the block whose payload `payload` is.
    BlockHeader& headerOf(void* const payload) noexcept
    {
        return *mpcabi::heap::detail::blockBeforePayload(payload);
    }

    /// Offset of `block` in the segment that starts at `segment`.
    std::uint64_t offsetIn(const void* const segment, const BlockHeader& block) noexcept
    {
        return mpcabi::heap::detail::offsetOf(static_cast<const unsigned char*>(segment), block);
    }

    /// True when `message` reports metadata that failed validation, naming `check`.
    bool namesFailedCheck(const char* const message, const char* const check) noexcept
    {
        return (std::strstr(message, "shared heap metadata failed validation") != nullptr) &&
               (std::strstr(message, check) != nullptr);
    }

    /// True when malloc(bytes) returns null with last error ProtocolMismatch for metadata that failed `check`.
    bool mallocFindsCorruption(mpcabi::heap::SharedHeap& heap, const std::size_t bytes, const char* const check)
    {
        mpcabi::detail::clearLastError();
        return (heap.malloc(bytes) == nullptr) &&
               (mpcabi::detail::lastErrorCode() == LastErrorCode::ProtocolMismatch) &&
               namesFailedCheck(mpcabi::detail::lastErrorMessage(), check);
    }

    /// True when free(pointer) sets last error ProtocolMismatch for metadata that failed `check`.
    bool freeFindsCorruption(mpcabi::heap::SharedHeap& heap, void* const pointer, const char* const check)
    {
        mpcabi::detail::clearLastError();
        heap.free(pointer);
        return (mpcabi::detail::lastErrorCode() == LastErrorCode::ProtocolMismatch) &&
               namesFailedCheck(mpcabi::detail::lastErrorMessage(), check);
    }

    /// True when free(pointer) changes nothing and sets last error InvalidArgument naming `reason`.
    bool freeRejects(mpcabi::heap::SharedHeap& heap, void* const pointer, const char* const reason)
    {
        mpcabi::detail::clearLastError();
        heap.free(pointer);
        return (mpcabi::detail::lastErrorCode() == LastErrorCode::InvalidArgument) &&
               (std::strstr(mpcabi::detail::lastErrorMessage(), reason) != nullptr);
    }

    /// True when the heap is retired: malloc returns null and free of `live` does nothing, both with last error
    /// Abandoned.
    bool isRetired(mpcabi::heap::SharedHeap& heap, void* const live)
    {
        mpcabi::detail::clearLastError();
        const bool mallocRefused =
            (heap.malloc(64U) == nullptr) && (mpcabi::detail::lastErrorCode() == LastErrorCode::Abandoned);
        mpcabi::detail::clearLastError();
        heap.free(live);
        return mallocRefused && (mpcabi::detail::lastErrorCode() == LastErrorCode::Abandoned);
    }

    /// A one-segment heap holding a free block of 112 bytes between two blocks in use. A request of 128 bytes
    /// searches the free list of that block first and finds the block too small, so it follows the block's link.
    struct HeapWithListedBlock final
    {
        explicit HeapWithListedBlock(const std::string& name)
            : owner{name, SegmentBytes, SegmentBytes, 1U}, listed{owner.malloc(112U)}, inUse{owner.malloc(64U)}
        {
            owner.free(listed);
        }

        BlockHeader& listedHeader() noexcept
        {
            return headerOf(listed);
        }

        std::uint64_t listedOffset() noexcept
        {
            return offsetIn(owner.heap().fixedBaseAddress(), listedHeader());
        }

        mpcabi::heap::ServerHeap owner;
        void* listed;
        void* inUse;
    };
} // namespace

TEST(SharedHeapValidation, FreeListCycleRetiresTheHeap)
{
    HeapWithListedBlock heap{heapName("free_list_cycle")};
    BlockHeader& block = heap.listedHeader();
    const std::uint64_t next = block.nextFreeOffset;
    // The list loops on its only block: the walk runs out of steps instead of spinning with the heap lock held.
    block.nextFreeOffset = heap.listedOffset();
    const bool found =
        mallocFindsCorruption(heap.owner.heap(), 128U, "block links visit more blocks than the segment can hold");
    block.nextFreeOffset = next;
    EXPECT_TRUE(found);
    EXPECT_TRUE(isRetired(heap.owner.heap(), heap.inUse));
}

TEST(SharedHeapValidation, FreeListOffsetOutOfRangeRetiresTheHeap)
{
    // Past the end of the segment, inside the segment header, and between two possible block headers.
    for (std::size_t variant = 0U; variant < 3U; ++variant)
    {
        HeapWithListedBlock heap{heapName("free_list_range_" + std::to_string(variant))};
        BlockHeader& block = heap.listedHeader();
        const std::uint64_t next = block.nextFreeOffset;
        const std::array<std::uint64_t, 3U> offsets{{SegmentBytes, 64U, heap.listedOffset() + 8U}};
        block.nextFreeOffset = offsets[variant];
        const bool found =
            mallocFindsCorruption(heap.owner.heap(), 128U, "block offset lies outside the segment or is misaligned");
        block.nextFreeOffset = next;
        EXPECT_TRUE(found);
        EXPECT_TRUE(isRetired(heap.owner.heap(), heap.inUse));
    }
}

TEST(SharedHeapValidation, BrokenBlockChainFoundByFreeRetiresTheHeap)
{
    // The freed block's own next offset, then the back link of the block after it.
    for (std::size_t variant = 0U; variant < 2U; ++variant)
    {
        mpcabi::heap::ServerHeap heap{heapName("broken_chain_" + std::to_string(variant)), SegmentBytes, SegmentBytes,
                                      1U};
        void* const first = heap.malloc(256U);
        void* const middle = heap.malloc(256U);
        void* const last = heap.malloc(256U);
        BlockHeader& changed = (variant == 0U) ? headerOf(middle) : headerOf(last);
        const BlockHeader saved = changed;
        if (variant == 0U)
        {
            // Still a block offset, but not where the block ends.
            changed.nextOffset += 64U;
        }
        else
        {
            changed.previousOffset = offsetIn(heap.heap().fixedBaseAddress(), headerOf(first));
        }
        const bool found = freeFindsCorruption(heap.heap(), middle,
                                               (variant == 0U) ? "next block offset is not the end of the block"
                                                               : "block chain links disagree");
        changed = saved;
        EXPECT_TRUE(found);
        EXPECT_TRUE(isRetired(heap.heap(), last));
    }
}

TEST(SharedHeapValidation, SegmentHeaderMismatchRetiresTheHeap)
{
    // Each checked field in a heap of its own; malloc and free check the header before they touch a block.
    const std::array<const char*, 4U> checks{
        {"segment header has no segment magic", "segment header names another segment",
         "segment header gives another segment size", "segment header gives another first block offset"}};
    for (std::size_t field = 0U; field < checks.size(); ++field)
    {
        mpcabi::heap::ServerHeap heap{heapName("segment_header_" + std::to_string(field)), SegmentBytes, SegmentBytes,
                                      1U};
        void* const live = heap.malloc(64U);
        SegmentHeader& header = *mpcabi::heap::detail::segmentAt(heap.heap().fixedBaseAddress());
        const SegmentHeader saved = header;
        switch (field)
        {
        case 0U:
            header.magic = 0U;
            break;
        case 1U:
            header.index = 1U;
            break;
        case 2U:
            header.bytes = 2U * SegmentBytes;
            break;
        default:
            header.firstBlockOffset = mpcabi::heap::FirstBlockOffset + mpcabi::heap::DefaultAlignment;
            break;
        }
        const bool found = ((field % 2U) == 0U) ? mallocFindsCorruption(heap.heap(), 64U, checks[field])
                                                : freeFindsCorruption(heap.heap(), live, checks[field]);
        header = saved;
        EXPECT_TRUE(found);
        EXPECT_TRUE(isRetired(heap.heap(), live));
    }
}

TEST(SharedHeapValidation, FreeOfANonBlockIsDetectedInTheSimpleCase)
{
    mpcabi::heap::ServerHeap heap{heapName("free_non_block"), SegmentBytes, SegmentBytes, 1U};
    auto* const first = static_cast<unsigned char*>(heap.malloc(256U));
    void* const second = heap.malloc(256U);
    auto* const segment = static_cast<unsigned char*>(heap.heap().fixedBaseAddress());
    const char* const reason = "not the payload of a block";
    // Inside a payload, where the bytes before the pointer hold no block header; misaligned; inside the segment
    // header.
    EXPECT_TRUE(freeRejects(heap.heap(), first + 16U, reason));
    EXPECT_TRUE(freeRejects(heap.heap(), first + 128U, reason));
    EXPECT_TRUE(freeRejects(heap.heap(), first + 1U, reason));
    EXPECT_TRUE(freeRejects(heap.heap(), segment + 8U, reason));

    // Nothing changed and the heap is not retired: both blocks are still in use and free normally.
    EXPECT_TRUE(heap.heap().checkInvariants());
    mpcabi::detail::clearLastError();
    heap.free(first);
    heap.free(second);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == LastErrorCode::None);
    EXPECT_TRUE(heap.heap().checkInvariants());
    void* const again = heap.malloc(256U);
    EXPECT_TRUE(again == first);
    heap.free(again);
}

TEST(SharedHeapValidation, DoubleFreeIsDetectedInTheSimpleCase)
{
    mpcabi::heap::ServerHeap heap{heapName("double_free"), SegmentBytes, SegmentBytes, 1U};
    void* const first = heap.malloc(256U);
    void* const middle = heap.malloc(256U);
    void* const last = heap.malloc(256U);
    heap.free(middle);
    // Its neighbours are in use, so the freed block keeps its header and is found free.
    EXPECT_TRUE(freeRejects(heap.heap(), middle, "free already"));

    // Nothing changed and the heap is not retired: the block is reused, and the others free normally.
    EXPECT_TRUE(heap.heap().checkInvariants());
    void* const again = heap.malloc(256U);
    EXPECT_TRUE(again == middle);
    mpcabi::detail::clearLastError();
    heap.free(first);
    heap.free(again);
    heap.free(last);
    EXPECT_TRUE(mpcabi::detail::lastErrorCode() == LastErrorCode::None);
    EXPECT_TRUE(heap.heap().checkInvariants());
}
