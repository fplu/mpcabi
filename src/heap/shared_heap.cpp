// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "heap_state.hpp"
#include "host_memory.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/detail/object_representation.hpp>
#include <mpcabi/detail/static_string.hpp>
#include <mpcabi/heap/detail/layout_access.hpp>
#include <mpcabi/heap/detail/testing.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/os/detail/initialization_gate.hpp>
#include <mpcabi/os/detail/publication.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/name.hpp>
#include <new>
#include <string>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace mpcabi::heap::detail
{
    MPCABI_BEGIN_NAMESPACE

    std::size_t hostPageBytes() noexcept
    {
#if defined(_WIN32)
        SYSTEM_INFO info{};
        ::GetSystemInfo(&info);
        return (info.dwPageSize == 0U) ? 4096U : static_cast<std::size_t>(info.dwPageSize);
#else
        const long value = ::sysconf(_SC_PAGESIZE);
        return (value <= 0L) ? 4096U : static_cast<std::size_t>(value);
#endif
    }

    std::size_t hostBaseAlignment() noexcept
    {
#if defined(_WIN32)
        SYSTEM_INFO info{};
        ::GetSystemInfo(&info);
        return (info.dwAllocationGranularity == 0U) ? 65536U : static_cast<std::size_t>(info.dwAllocationGranularity);
#else
        return hostPageBytes();
#endif
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap::detail

namespace mpcabi::heap
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        using detail::BlockHeader;
        using detail::HeapControlBlock;
        using detail::hostBaseAlignment;
        using detail::hostPageBytes;
        using detail::SegmentHeader;
        using detail::SegmentRecord;
        using mpcabi::detail::LastErrorCode;

        /// Aligns a value upward to the requested power-of-two alignment.
        std::size_t alignUp(const std::size_t value, const std::size_t alignment) noexcept
        {
            const std::size_t mask = alignment - 1U;
            return (value + mask) & ~mask;
        }

        /// Converts a size to uint64_t after prior validation.
        std::uint64_t toU64(const std::size_t value) noexcept
        {
            return static_cast<std::uint64_t>(value);
        }

        /// Converts a size to uint32_t after prior validation.
        std::uint32_t toU32(const std::size_t value) noexcept
        {
            return static_cast<std::uint32_t>(value);
        }

        /// Returns true when a multiplication would overflow size_t.
        bool multiplicationOverflows(const std::size_t left, const std::size_t right) noexcept
        {
            return (right != 0U) && (left > (std::numeric_limits<std::size_t>::max() / right));
        }

        /// Returns true when a value is an exact multiple of a non-zero divisor.
        bool isMultipleOf(const std::size_t value, const std::size_t divisor) noexcept
        {
            return (divisor != 0U) && ((value % divisor) == 0U);
        }

        /// True when a 64-bit value survives conversion to TTarget.
        template <typename TTarget>
        bool fitsIn(const std::uint64_t value) noexcept
        {
            return static_cast<std::uint64_t>(static_cast<TTarget>(value)) == value;
        }

        /// "0x" followed by the value in hexadecimal.
        std::string hexValue(const std::uint64_t value)
        {
            std::array<char, 24U> text{};
            static_cast<void>(
                std::snprintf(text.data(), text.size(), "0x%llx", static_cast<unsigned long long>(value)));
            return std::string{text.data()};
        }

        /// "0x" followed by the address in hexadecimal.
        std::string hexAddress(const std::uintptr_t address)
        {
            return hexValue(static_cast<std::uint64_t>(address));
        }

        [[noreturn]] void throwInvalidGeometry(const char* const field, const std::uint64_t value)
        {
            const std::string message =
                std::string{"invalid shared heap geometry: "} + field + " " + std::to_string(value);
            throw HeapError{LastErrorCode::ProtocolMismatch, message.c_str()};
        }

        /// The header of a control block as plain values, each read once: what an opener checks before it relies on
        /// anything after the header.
        struct ControlHeader final
        {
            std::uint64_t magic;
            std::uint32_t initState;
            std::uint32_t layoutVersion;
            std::uint32_t segmentCapacity;
            std::uint32_t objectNameBytes;
            std::uint32_t payloadAlignment;
            std::uint32_t controlBytes;
            std::uint32_t pointerBytes;
            std::uint32_t reserved0;
            std::array<std::uint64_t, 3U> reserved;
        };

        static_assert(sizeof(ControlHeader) == detail::HeapControlHeaderBytes, "a snapshot holds the whole header");

        /// Copies the header of a mapped control block; the mapping holds at least HeapControlHeaderBytes. The state is
        /// read first: once it is Ready, the other fields are the ones the creator published.
        ControlHeader snapshotHeader(const HeapControlBlock& control) noexcept
        {
            ControlHeader header{};
            header.initState = control.initState.load(std::memory_order_acquire);
            header.magic = control.magic.load(std::memory_order_acquire);
            header.layoutVersion = control.layoutVersion.load(std::memory_order_acquire);
            header.segmentCapacity = control.segmentCapacity;
            header.objectNameBytes = control.objectNameBytes;
            header.payloadAlignment = control.payloadAlignment;
            header.controlBytes = control.controlBytes;
            header.pointerBytes = control.pointerBytes;
            header.reserved0 = control.reserved0;
            header.reserved = control.reserved;
            return header;
        }

        /// Throws HeapError(ProtocolMismatch) "<field>: heap <heapValue>, this process <ownValue>".
        [[noreturn]] void throwHeaderMismatch(const char* const field, const std::uint64_t heapValue,
                                              const std::uint64_t ownValue)
        {
            const std::string message = std::string{field} + ": heap " + std::to_string(heapValue) + ", this process " +
                                        std::to_string(ownValue);
            throw HeapError{LastErrorCode::ProtocolMismatch, message.c_str()};
        }

        /// Throws HeapError(ProtocolMismatch) for an object under a heap's control name whose magic is set but is not
        /// HeapControlMagic, the only value a heap's creator writes there.
        [[noreturn]] void throwNotAHeap(const std::uint64_t magic)
        {
            const std::string message = "shared heap control object is not an mpcabi heap: magic " + hexValue(magic);
            throw HeapError{LastErrorCode::ProtocolMismatch, message.c_str()};
        }

        constexpr std::uint32_t stateValue(const detail::HeapInitState state) noexcept
        {
            return static_cast<std::uint32_t>(state);
        }

        /// True when `header` belongs to a heap its owner completed. Throws HeapError at once for an object whose magic
        /// no heap holds (ProtocolMismatch) and for a heap its owner failed to create (RuntimeError).
        bool isComplete(const ControlHeader& header, const char* const name)
        {
            if ((header.magic != 0U) && (header.magic != HeapControlMagic))
            {
                throwNotAHeap(header.magic);
            }
            if (header.initState == stateValue(detail::HeapInitState::Failed))
            {
                const std::string message = std::string{"shared heap "} + name + ": its owner failed to create it";
                throw HeapError{LastErrorCode::RuntimeError, message.c_str()};
            }
            return header.initState == stateValue(detail::HeapInitState::Ready);
        }

        /// Throws HeapError(Timeout): the owner of heap `name` is still creating it.
        [[noreturn]] void throwStillBeingCreated(const char* const name)
        {
#if defined(_WIN32)
            const char* const waited = " after HeapOptions::openTimeout or mpcabi_heap_options.open_timeout_ms";
#else
            const char* const waited = "";
#endif
            const std::string message = std::string{"shared heap "} + name + " is still being created" + waited;
            throw HeapError{LastErrorCode::Timeout, message.c_str()};
        }

        /// Checks a control block header against this build in this order: magic, layout version, pointer size, the
        /// two limits the layout depends on, payload alignment, and a control block size equal to this build's that
        /// the control object (`objectBytes`) holds. Throws HeapError(ProtocolMismatch) naming the first field that
        /// differs and both values.
        void requireCompatibleHeader(const ControlHeader& header, const std::size_t objectBytes)
        {
            if (header.magic != HeapControlMagic)
            {
                throwNotAHeap(header.magic);
            }
            if (header.layoutVersion != HeapLayoutVersion)
            {
                throwHeaderMismatch("shared heap layout version", header.layoutVersion, HeapLayoutVersion);
            }
            if (header.pointerBytes != sizeof(void*))
            {
                throwHeaderMismatch("pointer size", header.pointerBytes, sizeof(void*));
            }
            if (header.segmentCapacity != MaxHeapSegmentCount)
            {
                throwHeaderMismatch("MPCABI_MAX_HEAP_SEGMENT_COUNT", header.segmentCapacity, MaxHeapSegmentCount);
            }
            if (header.objectNameBytes != MaxHeapNameBytes)
            {
                throwHeaderMismatch("MPCABI_MAX_OBJECT_NAME_BYTES", header.objectNameBytes, MaxHeapNameBytes);
            }
            if (header.payloadAlignment != DefaultAlignment)
            {
                throwHeaderMismatch("heap payload alignment", header.payloadAlignment, DefaultAlignment);
            }
            if (header.controlBytes != sizeof(HeapControlBlock))
            {
                throwHeaderMismatch("shared heap control block size", header.controlBytes, sizeof(HeapControlBlock));
            }
            if (header.controlBytes > objectBytes)
            {
                const std::string message = "shared heap control object is smaller than its control block: object " +
                                            std::to_string(objectBytes) + " bytes, control block " +
                                            std::to_string(header.controlBytes) + " bytes";
                throw HeapError{LastErrorCode::ProtocolMismatch, message.c_str()};
            }
        }

        /// Reads the geometry fields of a published control block once and validates the 64-bit values before
        /// narrowing them: the window must fit the address space and hold whole segments of a supported size.
        /// Throws HeapError(ProtocolMismatch) naming the first invalid field and its value.
        detail::HeapGeometry snapshotGeometry(const HeapControlBlock& control)
        {
            const std::uint32_t fixedAddressRequired = control.fixedAddressRequired;
            const std::uint64_t base = control.fixedBaseAddress;
            const std::uint64_t reservedBytes = control.reservedBytes;
            const std::uint64_t segmentBytes = control.segmentBytes;
            const std::uint64_t maxSegments = control.maxSegments;
            const std::uint64_t pageBytes = toU64(hostPageBytes());
            if (fixedAddressRequired != 1U)
            {
                throwInvalidGeometry("fixedAddressRequired", fixedAddressRequired);
            }
            if ((base == 0U) || ((base % toU64(hostBaseAlignment())) != 0U) || (!fitsIn<std::uintptr_t>(base)))
            {
                throwInvalidGeometry("fixedBaseAddress", base);
            }
            if ((segmentBytes < MinimumSegmentBytes) || ((segmentBytes % pageBytes) != 0U) ||
                (segmentBytes > std::numeric_limits<std::uint32_t>::max()))
            {
                throwInvalidGeometry("segmentBytes", segmentBytes);
            }
            if ((maxSegments == 0U) || (maxSegments > MaxHeapSegmentCount))
            {
                throwInvalidGeometry("maxSegments", maxSegments);
            }
            // segmentBytes < 2^32 and maxSegments < 2^16, so their product fits in 64 bits.
            if (((reservedBytes % pageBytes) != 0U) || (reservedBytes < segmentBytes) ||
                (reservedBytes > (maxSegments * segmentBytes)) || (!fitsIn<std::size_t>(reservedBytes)) ||
                (static_cast<std::uintptr_t>(reservedBytes) >
                 (std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(base))))
            {
                throwInvalidGeometry("reservedBytes", reservedBytes);
            }
            return detail::HeapGeometry{static_cast<std::uintptr_t>(base), static_cast<std::size_t>(reservedBytes),
                                        static_cast<std::size_t>(segmentBytes), static_cast<std::size_t>(maxSegments)};
        }

        /// Throws HeapError(ProtocolMismatch) unless the heap lives at the base address the caller expects.
        void requireBaseAddress(const detail::HeapGeometry& geometry, const void* const expectedBaseAddress)
        {
            const std::uintptr_t requested = mpcabi::detail::addressFromPointer(expectedBaseAddress);
            if (geometry.base != requested)
            {
                const std::string message =
                    "fixed base address: heap " + hexAddress(geometry.base) + ", requested " + hexAddress(requested);
                throw HeapError{LastErrorCode::ProtocolMismatch, message.c_str()};
            }
        }

        /// Throws HeapError(ProtocolMismatch) naming the first field in which `published`, a later snapshot, differs
        /// from `reserved`, the geometry the window was reserved with: a peer changed the control block, or
        /// another heap took the name, after the first snapshot.
        void requireReservedGeometry(const detail::HeapGeometry& reserved, const detail::HeapGeometry& published)
        {
            std::string mismatch{};
            if (published.base != reserved.base)
            {
                mismatch =
                    "fixedBaseAddress heap " + hexAddress(published.base) + ", window " + hexAddress(reserved.base);
            }
            else if (published.reservedBytes != reserved.reservedBytes)
            {
                mismatch = "reservedBytes heap " + std::to_string(published.reservedBytes) + ", window " +
                           std::to_string(reserved.reservedBytes);
            }
            else if (published.segmentBytes != reserved.segmentBytes)
            {
                mismatch = "segmentBytes heap " + std::to_string(published.segmentBytes) + ", window granule " +
                           std::to_string(reserved.segmentBytes);
            }
            else if (published.maxSegments != reserved.maxSegments)
            {
                mismatch = "maxSegments heap " + std::to_string(published.maxSegments) + ", window " +
                           std::to_string(reserved.maxSegments);
            }
            else
            {
                return;
            }
            const std::string message = "shared heap geometry does not match the reserved window: " + mismatch;
            throw HeapError{LastErrorCode::ProtocolMismatch, message.c_str()};
        }

        /// Returns the ceiling of numerator / denominator for validated non-zero operands.
        std::size_t ceilDiv(const std::size_t numerator, const std::size_t denominator) noexcept
        {
            return (numerator / denominator) + (((numerator % denominator) == 0U) ? 0U : 1U);
        }

        /// Returns one segment's first logical page index.
        std::uint32_t firstPageIndexOf(const std::size_t segmentIndex, const std::size_t segmentBytes,
                                       const std::size_t pageBytes) noexcept
        {
            return toU32((segmentIndex * segmentBytes) / pageBytes);
        }

        /// Returns one segment's logical page coverage.
        std::uint32_t pageCountOf(const std::size_t segmentBytes, const std::size_t pageBytes) noexcept
        {
            return toU32(ceilDiv(segmentBytes, pageBytes));
        }

        static_assert(MaxHeapNameBytes == os::MaxObjectNameBytes, "heap names are checked as object names");

        /// Throws HeapError InvalidArgument for a null name, and InvalidName, giving the limit, for a name that is not
        /// 1 to MaxHeapNameLength characters from [A-Za-z0-9._-].
        void requireValidHeapName(const char* const name)
        {
            if (name == nullptr)
            {
                throw HeapError{LastErrorCode::InvalidArgument, "shared heap name is null"};
            }
            if (!os::isValidObjectName(name))
            {
                const std::string message = "shared heap name is invalid: it needs 1 to " +
                                            std::to_string(MaxHeapNameLength) +
                                            " characters from [A-Za-z0-9._-] (MPCABI_MAX_OBJECT_NAME_BYTES)";
                throw HeapError{LastErrorCode::InvalidName, message.c_str()};
            }
        }

        /// Copies a validated heap name into a fixed array.
        void copyName(std::array<char, MaxHeapNameBytes>& target, const char* const source)
        {
            target.fill('\0');
            const std::size_t length = std::strlen(source);
            if (length >= target.size())
            {
                throw HeapError{LastErrorCode::InvalidArgument, "shared heap name is too long"};
            }
            mpcabi::detail::copyBytes(target.data(), source, length);
        }

        /// Name of an object of a heap: the heap name and a suffix, a shared-object name.
        using HeapObjectName = mpcabi::detail::StaticString<os::MaxSharedObjectNameBytes>;

        constexpr std::size_t decimalDigitCount(std::size_t value) noexcept
        {
            std::size_t digits = 1U;
            while (value >= 10U)
            {
                value /= 10U;
                ++digits;
            }
            return digits;
        }

        // With these, every object name of a valid heap name is a valid shared-object name.
        static_assert((sizeof(".heap.control") - 1U) <= os::MaxDerivedNameSuffixLength, "control name suffix");
        static_assert(((sizeof(".heap.segment.") - 1U) + decimalDigitCount(MaxHeapSegmentCount - 1U)) <=
                          os::MaxDerivedNameSuffixLength,
                      "segment name suffix");

        /// Throws HeapError(InvalidName) unless `name` is a valid shared-object name.
        void requireDerivedName(const HeapObjectName& name)
        {
            if (name.truncated() || (!os::isValidSharedObjectName(name.c_str())))
            {
                throw HeapError{LastErrorCode::InvalidName, "shared heap object name is invalid"};
            }
        }

        /// steady_clock::now() + timeout, or the latest time point when that does not fit; past for a negative timeout.
        std::chrono::steady_clock::time_point deadlineAfter(const std::chrono::milliseconds timeout) noexcept
        {
            const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
            const auto room = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::time_point::max() - now);
            return (timeout >= room) ? std::chrono::steady_clock::time_point::max() : (now + timeout);
        }

        /// "<name>.heap.control".
        HeapObjectName controlName(const char* const name)
        {
            HeapObjectName result{};
            result.append(name);
            result.append(".heap.control");
            requireDerivedName(result);
            return result;
        }

        /// "<name>.heap.segment.<index>".
        HeapObjectName segmentName(const char* const name, const std::size_t index)
        {
            HeapObjectName result{};
            result.append(name);
            result.append(".heap.segment.");
            result.appendUnsigned(static_cast<std::uint64_t>(index));
            requireDerivedName(result);
            return result;
        }

        /// Stores a TLSF-style free-list index.
        struct TlsfIndex final
        {
            /// First-level list index.
            std::size_t first;

            /// Second-level list index.
            std::size_t second;
        };

        /// Maps a block size to a TLSF-style first and second level.
        TlsfIndex mapSizeToTlsfIndex(const std::size_t bytes) noexcept
        {
            std::size_t first = 0U;
            std::size_t classLow = DefaultAlignment;
            while (((classLow << 1U) < bytes) && ((first + 1U) < TlsfFirstLevelCount))
            {
                classLow <<= 1U;
                ++first;
            }
            const std::size_t classHigh = classLow << 1U;
            const std::size_t span = (classHigh > classLow) ? (classHigh - classLow) : DefaultAlignment;
            const std::size_t step = std::max<std::size_t>(DefaultAlignment, span / TlsfSecondLevelCount);
            std::size_t second = (bytes > classLow) ? ((bytes - classLow) / step) : 0U;
            if (second >= TlsfSecondLevelCount)
            {
                second = TlsfSecondLevelCount - 1U;
            }
            return TlsfIndex{first, second};
        }

        /// Sets the bitmap bits for one non-empty TLSF-style list.
        void setTlsfBits(SegmentHeader& segment, const TlsfIndex index) noexcept
        {
            segment.firstLevelBitmap |= static_cast<std::uint32_t>(1UL << index.first);
            segment.secondLevelBitmap[index.first] |= static_cast<std::uint32_t>(1UL << index.second);
        }

        /// Clears the bitmap bits of a TLSF-style list that became empty.
        void clearTlsfBits(SegmentHeader& segment, const TlsfIndex index) noexcept
        {
            segment.secondLevelBitmap[index.first] &=
                static_cast<std::uint32_t>(~static_cast<std::uint32_t>(1UL << index.second));
            if (segment.secondLevelBitmap[index.first] == 0U)
            {
                segment.firstLevelBitmap &= static_cast<std::uint32_t>(~static_cast<std::uint32_t>(1UL << index.first));
            }
        }

        /// One operation on the blocks of a mapped segment, and the first check its metadata failed. Every value
        /// the operation reads from the segment is checked against this process's validated geometry before it is
        /// used, and only the checked copy is used.
        struct SegmentScope final
        {
            /// The segment's address in this process.
            unsigned char* base;

            /// The segment's size from the validated geometry, never from shared memory.
            std::size_t bytes;

            std::size_t index;

            /// Block headers the operation may still read, shared by all its walks. A segment holds fewer than
            /// bytes / sizeof(BlockHeader) blocks, so a valid walk never runs out: running out means the links loop.
            std::size_t steps;

            /// The check that failed first, null while every check passed.
            const char* failure;

            /// Segment offset of the header that failed the check.
            std::uint64_t failureOffset;
        };

        SegmentScope segmentScope(void* const data, const std::size_t bytes, const std::size_t index) noexcept
        {
            return SegmentScope{detail::mutableBytes(data), bytes, index, bytes / sizeof(BlockHeader), nullptr, 0U};
        }

        /// Records the first failed check of a scope and returns false, for the caller to pass on.
        bool fail(SegmentScope& scope, const char* const check, const std::uint64_t offset) noexcept
        {
            if (scope.failure == nullptr)
            {
                scope.failure = check;
                scope.failureOffset = offset;
            }
            return false;
        }

        /// Checks the segment header, each field read once: the magic, the index and size the heap expects, and the
        /// first block offset of this layout.
        bool checkSegmentHeader(SegmentScope& scope) noexcept
        {
            const SegmentHeader& header = *detail::segmentAt(scope.base);
            const std::uint64_t magic = header.magic;
            const std::uint32_t index = header.index;
            const std::uint64_t bytes = header.bytes;
            const std::uint64_t firstBlockOffset = header.firstBlockOffset;
            if (magic != HeapSegmentMagic)
            {
                return fail(scope, "segment header has no segment magic", 0U);
            }
            if (index != scope.index)
            {
                return fail(scope, "segment header names another segment", 0U);
            }
            if (bytes != scope.bytes)
            {
                return fail(scope, "segment header gives another segment size", 0U);
            }
            if (firstBlockOffset != FirstBlockOffset)
            {
                return fail(scope, "segment header gives another first block offset", 0U);
            }
            return true;
        }

        /// One block header as read from the segment, each field once. Checks and every later step use only these
        /// values.
        struct BlockSnapshot final
        {
            std::uint64_t offset;
            std::uint64_t magic;
            std::uint64_t payloadBytes;
            std::uint64_t previousOffset;
            std::uint64_t nextOffset;
            std::uint64_t previousFreeOffset;
            std::uint64_t nextFreeOffset;
            bool free;
        };

        /// True when a block header can start at `offset`: after the segment header, aligned, and whole inside the
        /// segment.
        bool isBlockOffset(const SegmentScope& scope, const std::uint64_t offset) noexcept
        {
            return (offset >= FirstBlockOffset) && (offset <= (scope.bytes - sizeof(BlockHeader))) &&
                   ((offset % DefaultAlignment) == 0U);
        }

        /// Copies the header of the block at `offset`, which isBlockOffset accepted.
        BlockSnapshot snapshotBlock(const SegmentScope& scope, const std::uint64_t offset) noexcept
        {
            const BlockHeader& header = *detail::blockAt(scope.base, offset);
            BlockSnapshot block{};
            block.offset = offset;
            block.magic = header.magic;
            block.payloadBytes = header.payloadBytes;
            block.previousOffset = header.previousOffset;
            block.nextOffset = header.nextOffset;
            block.previousFreeOffset = header.previousFreeOffset;
            block.nextFreeOffset = header.nextFreeOffset;
            block.free = header.free != 0U;
            return block;
        }

        /// Checks a snapshot against the segment: the magic, a payload that ends inside the segment, a next offset at
        /// that end (zero only for the block that ends the segment), and a previous offset that is zero exactly for
        /// the first block and lies before the block otherwise.
        bool checkBlock(SegmentScope& scope, const BlockSnapshot& block) noexcept
        {
            if (block.magic != HeapBlockMagic)
            {
                return fail(scope, "block header has no block magic", block.offset);
            }
            if (block.payloadBytes > (scope.bytes - block.offset - sizeof(BlockHeader)))
            {
                return fail(scope, "block payload reaches past the segment end", block.offset);
            }
            const std::uint64_t end = block.offset + sizeof(BlockHeader) + block.payloadBytes;
            if ((block.nextOffset == 0U) ? (end != scope.bytes) : (block.nextOffset != end))
            {
                return fail(scope, "next block offset is not the end of the block", block.offset);
            }
            const bool first = block.offset == FirstBlockOffset;
            if (first ? (block.previousOffset != 0U)
                      : ((block.previousOffset == 0U) || (block.previousOffset >= block.offset)))
            {
                return fail(scope, "previous block offset does not lie before the block", block.offset);
            }
            return true;
        }

        /// isBlockOffset, snapshotBlock and checkBlock, for one step of the scope.
        bool readBlock(SegmentScope& scope, const std::uint64_t offset, BlockSnapshot& block) noexcept
        {
            if (scope.steps == 0U)
            {
                return fail(scope, "block links visit more blocks than the segment can hold", offset);
            }
            --scope.steps;
            if (!isBlockOffset(scope, offset))
            {
                return fail(scope, "block offset lies outside the segment or is misaligned", offset);
            }
            block = snapshotBlock(scope, offset);
            return checkBlock(scope, block);
        }

        /// readBlock for a block reached through free list `list`: it must be free and of that list's size class.
        bool readListedBlock(SegmentScope& scope, const std::uint64_t offset, const TlsfIndex list,
                             BlockSnapshot& block) noexcept
        {
            if (!readBlock(scope, offset, block))
            {
                return false;
            }
            if (!block.free)
            {
                return fail(scope, "free list holds a block in use", offset);
            }
            const TlsfIndex expected = mapSizeToTlsfIndex(static_cast<std::size_t>(block.payloadBytes));
            if ((expected.first != list.first) || (expected.second != list.second))
            {
                return fail(scope, "free list holds a block of another size class", offset);
            }
            return true;
        }

        /// Pushes the block at `offset`, of `payloadBytes`, on the free list of its size class and marks it free. The
        /// old head must be another free block of that list, without a previous block.
        bool insertFreeBlock(SegmentScope& scope, const std::uint64_t offset, const std::uint64_t payloadBytes) noexcept
        {
            SegmentHeader& segment = *detail::segmentAt(scope.base);
            const TlsfIndex list = mapSizeToTlsfIndex(static_cast<std::size_t>(payloadBytes));
            std::uint64_t& head = segment.freeListHeads[list.first][list.second];
            const std::uint64_t oldHead = head;
            if (oldHead == offset)
            {
                return fail(scope, "free list holds the block already", offset);
            }
            if (oldHead != 0U)
            {
                BlockSnapshot first{};
                if (!readListedBlock(scope, oldHead, list, first))
                {
                    return false;
                }
                if (first.previousFreeOffset != 0U)
                {
                    return fail(scope, "free list head has a previous block", oldHead);
                }
                detail::blockAt(scope.base, oldHead)->previousFreeOffset = offset;
            }
            BlockHeader& block = *detail::blockAt(scope.base, offset);
            block.previousFreeOffset = 0U;
            block.nextFreeOffset = oldHead;
            block.free = 1U;
            head = offset;
            setTlsfBits(segment, list);
            return true;
        }

        /// Unlinks the free block `block` from its list. Its neighbours in the list must be free blocks of that list
        /// that link back to it, and without a previous block it must head the list.
        bool removeFreeBlock(SegmentScope& scope, const BlockSnapshot& block) noexcept
        {
            SegmentHeader& segment = *detail::segmentAt(scope.base);
            const TlsfIndex list = mapSizeToTlsfIndex(static_cast<std::size_t>(block.payloadBytes));
            std::uint64_t& head = segment.freeListHeads[list.first][list.second];
            if ((block.previousFreeOffset == block.offset) || (block.nextFreeOffset == block.offset))
            {
                // A block linked to itself would also pass the checks that its neighbours link back to it.
                return fail(scope, "free block links to itself", block.offset);
            }
            if (block.previousFreeOffset == 0U)
            {
                const std::uint64_t headOffset = head;
                if (headOffset != block.offset)
                {
                    return fail(scope, "free block without a previous block does not head its list", block.offset);
                }
            }
            else
            {
                BlockSnapshot previous{};
                if (!readListedBlock(scope, block.previousFreeOffset, list, previous))
                {
                    return false;
                }
                if (previous.nextFreeOffset != block.offset)
                {
                    return fail(scope, "free list links disagree", previous.offset);
                }
            }
            if (block.nextFreeOffset != 0U)
            {
                BlockSnapshot next{};
                if (!readListedBlock(scope, block.nextFreeOffset, list, next))
                {
                    return false;
                }
                if (next.previousFreeOffset != block.offset)
                {
                    return fail(scope, "free list links disagree", next.offset);
                }
                detail::blockAt(scope.base, next.offset)->previousFreeOffset = block.previousFreeOffset;
            }
            if (block.previousFreeOffset == 0U)
            {
                head = block.nextFreeOffset;
                if (block.nextFreeOffset == 0U)
                {
                    clearTlsfBits(segment, list);
                }
            }
            else
            {
                detail::blockAt(scope.base, block.previousFreeOffset)->nextFreeOffset = block.nextFreeOffset;
            }
            BlockHeader& header = *detail::blockAt(scope.base, block.offset);
            header.previousFreeOffset = 0U;
            header.nextFreeOffset = 0U;
            return true;
        }

        /// Finds the first free block of at least `bytes` payload bytes in the lists from the size class of `bytes`
        /// up. False when there is none, or when the metadata failed a check, which the scope then names. The walk
        /// follows only next links, so a loop in a list ends when the scope's steps run out.
        bool findFreeBlock(SegmentScope& scope, const std::size_t bytes, BlockSnapshot& found) noexcept
        {
            const SegmentHeader& segment = *detail::segmentAt(scope.base);
            const TlsfIndex start = mapSizeToTlsfIndex(bytes);
            for (std::size_t first = start.first; first < TlsfFirstLevelCount; ++first)
            {
                const std::size_t secondStart = (first == start.first) ? start.second : 0U;
                for (std::size_t second = secondStart; second < TlsfSecondLevelCount; ++second)
                {
                    std::uint64_t current = segment.freeListHeads[first][second];
                    while (current != 0U)
                    {
                        BlockSnapshot block{};
                        if (!readListedBlock(scope, current, TlsfIndex{first, second}, block))
                        {
                            return false;
                        }
                        if (block.payloadBytes >= bytes)
                        {
                            found = block;
                            return true;
                        }
                        current = block.nextFreeOffset;
                    }
                }
            }
            return false;
        }

        bool containsAddress(const std::uintptr_t address, const std::uintptr_t base, const std::size_t bytes) noexcept
        {
            return (address >= base) && ((address - base) < bytes);
        }

        /// Splits `block`, which left its list and is about to be handed out, after `requestedBytes` when the rest
        /// holds a block header and more than DefaultAlignment payload bytes; the rest becomes a free block. Updates
        /// `block`.
        bool splitBlock(SegmentScope& scope, BlockSnapshot& block, const std::size_t requestedBytes) noexcept
        {
            const std::uint64_t requested = static_cast<std::uint64_t>(requestedBytes);
            if (block.payloadBytes <= (requested + sizeof(BlockHeader) + DefaultAlignment))
            {
                return true;
            }
            const std::uint64_t tailOffset = block.offset + sizeof(BlockHeader) + requested;
            const std::uint64_t tailBytes = block.payloadBytes - requested - sizeof(BlockHeader);
            if (block.nextOffset != 0U)
            {
                BlockSnapshot next{};
                if (!readBlock(scope, block.nextOffset, next))
                {
                    return false;
                }
                if (next.previousOffset != block.offset)
                {
                    return fail(scope, "block chain links disagree", next.offset);
                }
                detail::blockAt(scope.base, next.offset)->previousOffset = tailOffset;
            }
            BlockHeader& tail = *detail::blockAt(scope.base, tailOffset);
            tail.magic = HeapBlockMagic;
            tail.payloadBytes = tailBytes;
            tail.previousOffset = block.offset;
            tail.nextOffset = block.nextOffset;
            tail.previousFreeOffset = 0U;
            tail.nextFreeOffset = 0U;
            tail.free = 1U;
            tail.reserved.fill(0U);
            BlockHeader& header = *detail::blockAt(scope.base, block.offset);
            header.payloadBytes = requested;
            header.nextOffset = tailOffset;
            block.payloadBytes = requested;
            block.nextOffset = tailOffset;
            return insertFreeBlock(scope, tailOffset, tailBytes);
        }

        /// Makes `first` cover `second`, the block right after it: the block after `second`, if any, links back to
        /// `first`, and `second`'s header loses its magic, so a later free of its payload is noticed. Updates `first`.
        bool joinBlocks(SegmentScope& scope, BlockSnapshot& first, const BlockSnapshot& second) noexcept
        {
            if (second.nextOffset != 0U)
            {
                BlockSnapshot after{};
                if (!readBlock(scope, second.nextOffset, after))
                {
                    return false;
                }
                if (after.previousOffset != second.offset)
                {
                    return fail(scope, "block chain links disagree", after.offset);
                }
                detail::blockAt(scope.base, after.offset)->previousOffset = first.offset;
            }
            first.payloadBytes += sizeof(BlockHeader) + second.payloadBytes;
            first.nextOffset = second.nextOffset;
            BlockHeader& header = *detail::blockAt(scope.base, first.offset);
            header.payloadBytes = first.payloadBytes;
            header.nextOffset = first.nextOffset;
            detail::blockAt(scope.base, second.offset)->magic = 0U;
            return true;
        }

        /// Merges `block`, in use and about to be freed, with a free next and a free previous block, which leave
        /// their lists. Afterwards `block` describes the merged block, which is in no list yet.
        bool coalesce(SegmentScope& scope, BlockSnapshot& block) noexcept
        {
            if (block.nextOffset != 0U)
            {
                BlockSnapshot next{};
                if (!readBlock(scope, block.nextOffset, next))
                {
                    return false;
                }
                if (next.previousOffset != block.offset)
                {
                    return fail(scope, "block chain links disagree", next.offset);
                }
                if (next.free && ((!removeFreeBlock(scope, next)) || (!joinBlocks(scope, block, next))))
                {
                    return false;
                }
            }
            if (block.previousOffset != 0U)
            {
                BlockSnapshot previous{};
                if (!readBlock(scope, block.previousOffset, previous))
                {
                    return false;
                }
                if (previous.nextOffset != block.offset)
                {
                    return fail(scope, "block chain links disagree", previous.offset);
                }
                if (previous.free)
                {
                    if ((!removeFreeBlock(scope, previous)) || (!joinBlocks(scope, previous, block)))
                    {
                        return false;
                    }
                    block = previous;
                }
            }
            return true;
        }

        /// Writes the header and the single free block of a new segment, unless it already holds a segment header.
        void initializeSegment(void* const data, const std::size_t bytes, const std::size_t index) noexcept
        {
            if ((data == nullptr) || (bytes < MinimumSegmentBytes))
            {
                return;
            }
            auto* const header = static_cast<SegmentHeader*>(data);
            if (header->magic == HeapSegmentMagic)
            {
                return;
            }
            mpcabi::detail::zeroBytes(data, bytes);
            header->magic = HeapSegmentMagic;
            header->index = toU32(index);
            header->reserved = 0U;
            header->bytes = toU64(bytes);
            const std::size_t pageBytes = hostPageBytes();
            header->firstPageIndex = firstPageIndexOf(index, bytes, pageBytes);
            header->pageCount = pageCountOf(bytes, pageBytes);
            header->firstBlockOffset = toU64(FirstBlockOffset);
            header->firstLevelBitmap = 0U;
            for (std::uint32_t& bitmap : header->secondLevelBitmap)
            {
                bitmap = 0U;
            }
            for (auto& row : header->freeListHeads)
            {
                row.fill(0U);
            }
            auto* const block = detail::blockFromOffset(detail::mutableBytes(data), FirstBlockOffset);
            block->magic = HeapBlockMagic;
            block->payloadBytes = toU64(bytes - FirstBlockOffset - sizeof(BlockHeader));
            block->previousOffset = 0U;
            block->nextOffset = 0U;
            block->previousFreeOffset = 0U;
            block->nextFreeOffset = 0U;
            block->free = 1U;
            block->reserved.fill(0U);
            const TlsfIndex list = mapSizeToTlsfIndex(static_cast<std::size_t>(block->payloadBytes));
            header->freeListHeads[list.first][list.second] = toU64(FirstBlockOffset);
            setTlsfBits(*header, list);
        }

        /// Allocates `bytes`, a multiple of DefaultAlignment, from the scope's segment; the caller holds the heap
        /// lock. Null when no free block of the segment is large enough, or when the metadata failed a check, which
        /// the scope then names.
        void* allocateFromSegment(SegmentScope& scope, const std::size_t bytes) noexcept
        {
            BlockSnapshot block{};
            if ((!checkSegmentHeader(scope)) || (!findFreeBlock(scope, bytes, block)) ||
                (!removeFreeBlock(scope, block)) || (!splitBlock(scope, block, bytes)))
            {
                return nullptr;
            }
            BlockHeader& header = *detail::blockAt(scope.base, block.offset);
            header.free = 0U;
            return detail::payloadAfter(header);
        }

        /// Outcome of freeing a pointer of one segment.
        enum class FreeOutcome : std::uint8_t
        {
            Freed,

            /// No block header precedes the pointer; nothing changed.
            NotABlock,

            /// The block is free already; nothing changed.
            AlreadyFree,

            /// The metadata failed a check, which the scope names.
            Corrupt
        };

        /// Frees the block whose payload starts `payloadOffset` bytes into the scope's segment; the caller holds the
        /// heap lock. A pointer that is not the payload of a block in use is a caller error that free notices only in
        /// the simple cases, a block header without the magic or a free block, and that changes nothing.
        FreeOutcome freeInSegment(SegmentScope& scope, const std::uint64_t payloadOffset) noexcept
        {
            if (!checkSegmentHeader(scope))
            {
                return FreeOutcome::Corrupt;
            }
            if (payloadOffset < (FirstBlockOffset + sizeof(BlockHeader)))
            {
                return FreeOutcome::NotABlock;
            }
            const std::uint64_t offset = payloadOffset - sizeof(BlockHeader);
            if (!isBlockOffset(scope, offset))
            {
                return FreeOutcome::NotABlock;
            }
            BlockSnapshot block = snapshotBlock(scope, offset);
            if (block.magic != HeapBlockMagic)
            {
                return FreeOutcome::NotABlock;
            }
            if (block.free)
            {
                return FreeOutcome::AlreadyFree;
            }
            if ((!checkBlock(scope, block)) || (!coalesce(scope, block)) ||
                (!insertFreeBlock(scope, block.offset, block.payloadBytes)))
            {
                return FreeOutcome::Corrupt;
            }
            return FreeOutcome::Freed;
        }

        /// True when the control block's magic, the segment count (read once by the caller) and the segment table
        /// agree with the validated geometry.
        bool controlIsConsistent(const HeapControlBlock& control, const detail::HeapGeometry& geometry,
                                 const std::size_t count) noexcept
        {
            if ((control.magic.load(std::memory_order_acquire) != HeapControlMagic) || (count > geometry.maxSegments))
            {
                return false;
            }
            for (std::size_t index = 0U; index < control.segments.size(); ++index)
            {
                const SegmentRecord& record = control.segments[index];
                const bool active = record.active.load(std::memory_order_acquire) != 0U;
                if (index >= count)
                {
                    // An active record past the count is a segment whose creation was cut short.
                    if (active)
                    {
                        return false;
                    }
                    continue;
                }
                if ((!active) || (record.committed.load(std::memory_order_acquire) == 0U) ||
                    (record.index != toU32(index)) || (record.objectId != toU32(index)) ||
                    (record.bytes != toU64(geometry.segmentBytes)))
                {
                    return false;
                }
            }
            return true;
        }

        /// True when a mapped segment's header, block chain, free lists and bitmaps agree with each other, and every
        /// block and payload is aligned. This is the check of checkInvariants() and of the recovery after an owner
        /// died; it reads through the same checks as the allocator.
        bool segmentIsConsistent(void* const data, const std::size_t bytes, const std::size_t index) noexcept
        {
            SegmentScope scope = segmentScope(data, bytes, index);
            if (!checkSegmentHeader(scope))
            {
                return false;
            }
            const std::uintptr_t base = mpcabi::detail::addressFromPointer(data);

            // Physical chain: blocks tile the segment from FirstBlockOffset, links agree, payloads are aligned, and no
            // two free blocks touch (free coalesces).
            std::uint64_t current = FirstBlockOffset;
            std::uint64_t previous = 0U;
            std::size_t freeBlocks = 0U;
            bool previousFree = false;
            while (current != 0U)
            {
                BlockSnapshot block{};
                if (!readBlock(scope, current, block))
                {
                    return false;
                }
                const std::uintptr_t payload = base + static_cast<std::uintptr_t>(block.offset) + sizeof(BlockHeader);
                if ((block.previousOffset != previous) || ((payload % DefaultAlignment) != 0U) ||
                    ((block.payloadBytes % DefaultAlignment) != 0U) || (block.free && previousFree) ||
                    ((!block.free) && ((block.previousFreeOffset != 0U) || (block.nextFreeOffset != 0U))))
                {
                    return false;
                }
                freeBlocks += block.free ? 1U : 0U;
                previousFree = block.free;
                previous = current;
                current = block.nextOffset;
            }

            // Free lists, with steps of their own after the chain: every listed block is free and of its list's size
            // class, links agree both ways, and the bitmaps mark exactly the non-empty lists.
            scope.steps = bytes / sizeof(BlockHeader);
            const SegmentHeader& header = *detail::segmentAt(scope.base);
            const std::uint32_t firstLevelBitmap = header.firstLevelBitmap;
            std::size_t listed = 0U;
            for (std::size_t first = 0U; first < TlsfFirstLevelCount; ++first)
            {
                const std::uint32_t secondLevelBitmap = header.secondLevelBitmap[first];
                if ((((firstLevelBitmap >> first) & 1U) != 0U) != (secondLevelBitmap != 0U))
                {
                    return false;
                }
                for (std::size_t second = 0U; second < TlsfSecondLevelCount; ++second)
                {
                    std::uint64_t node = header.freeListHeads[first][second];
                    if ((((secondLevelBitmap >> second) & 1U) != 0U) != (node != 0U))
                    {
                        return false;
                    }
                    std::uint64_t previousNode = 0U;
                    while (node != 0U)
                    {
                        BlockSnapshot block{};
                        if ((!readListedBlock(scope, node, TlsfIndex{first, second}, block)) ||
                            (block.previousFreeOffset != previousNode))
                        {
                            return false;
                        }
                        ++listed;
                        previousNode = node;
                        node = block.nextFreeOffset;
                    }
                }
            }
            return listed == freeBlocks;
        }

        /// Throws HeapError(InvalidArgument) for creation parameters no heap can have.
        void validateCreateParameters(const std::size_t reservedBytes, const std::size_t segmentBytes,
                                      const std::size_t maxSegments)
        {
            if ((reservedBytes < MinimumSegmentBytes) || (segmentBytes < MinimumSegmentBytes))
            {
                throw HeapError{LastErrorCode::InvalidArgument, "shared heap segment size is too small"};
            }
            const std::size_t pageBytes = hostPageBytes();
            if ((!isMultipleOf(reservedBytes, pageBytes)) || (!isMultipleOf(segmentBytes, pageBytes)))
            {
                throw HeapError{LastErrorCode::InvalidArgument,
                                "shared heap sizes must be multiples of the host page size"};
            }
            if ((maxSegments == 0U) || (maxSegments > MaxHeapSegmentCount))
            {
                throw HeapError{LastErrorCode::InvalidArgument,
                                "shared heap segment count is outside supported bounds"};
            }
            if (reservedBytes < segmentBytes)
            {
                throw HeapError{LastErrorCode::InvalidArgument,
                                "shared heap reserved size is smaller than one segment"};
            }
            if (segmentBytes > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()))
            {
                throw HeapError{LastErrorCode::InvalidArgument,
                                "shared heap segment size exceeds allocator metadata range"};
            }
            if ((reservedBytes / segmentBytes) == 0U)
            {
                throw HeapError{LastErrorCode::InvalidArgument, "shared heap cannot contain a segment"};
            }
            const bool backedCapacityOverflows = multiplicationOverflows(maxSegments, segmentBytes);
            if ((!backedCapacityOverflows) && (reservedBytes > (maxSegments * segmentBytes)))
            {
                throw HeapError{LastErrorCode::InvalidArgument,
                                "shared heap reserved size exceeds configured segment capacity"};
            }
        }

        /// Last error code and message of a segment that could not be mapped.
        struct SegmentFailureReport final
        {
            mpcabi::detail::LastErrorCode code;
            mpcabi::detail::StaticString<256U> message;
        };

        /// Describes a committed segment that could not be mapped (OsError) or segment metadata that failed
        /// validation (ProtocolMismatch). With `countInvalid`, `index` is a segment count above `maxSegments` or below
        /// a segment that exists.
        SegmentFailureReport describeSegmentFailure(const std::size_t index, const detail::SegmentMapping result,
                                                    const int error, const bool countInvalid,
                                                    const std::size_t maxSegments) noexcept
        {
            SegmentFailureReport report{mpcabi::detail::LastErrorCode::ProtocolMismatch,
                                        mpcabi::detail::StaticString<256U>{}};
            if (countInvalid)
            {
                report.message.append("shared heap metadata failed validation: segment count ");
                report.message.appendUnsigned(static_cast<std::uint64_t>(index));
                if (index <= maxSegments)
                {
                    report.message.append(", but segment ");
                    report.message.appendUnsigned(static_cast<std::uint64_t>(index));
                    report.message.append(" exists");
                    return report;
                }
                report.message.append(" exceeds the maximum ");
                report.message.appendUnsigned(static_cast<std::uint64_t>(maxSegments));
                return report;
            }
            if (result == detail::SegmentMapping::Failed)
            {
                report.code = mpcabi::detail::LastErrorCode::OsError;
                report.message.append("could not map shared heap segment ");
                report.message.appendUnsigned(static_cast<std::uint64_t>(index));
                report.message.append(": ");
                report.message.append(detail::systemErrorText(error).c_str());
                return report;
            }
            report.message.append("shared heap metadata failed validation: segment ");
            report.message.appendUnsigned(static_cast<std::uint64_t>(index));
            if (result == detail::SegmentMapping::OutOfWindow)
            {
                report.message.append(" lies outside the heap window");
            }
            else if (result == detail::SegmentMapping::Corrupt)
            {
                report.message.append(" has a record that does not match the heap geometry");
            }
            else
            {
                report.message.append(" is counted but not committed");
            }
            return report;
        }

        /// "shared heap metadata failed validation: segment <i>, offset <o>: <check>", for a segment operation that
        /// found metadata failing a check.
        mpcabi::detail::StaticString<256U> describeCorruption(const SegmentScope& scope) noexcept
        {
            mpcabi::detail::StaticString<256U> message{"shared heap metadata failed validation: segment "};
            message.appendUnsigned(static_cast<std::uint64_t>(scope.index));
            message.append(", offset ");
            message.appendUnsigned(scope.failureOffset);
            message.append(": ");
            message.append(scope.failure);
            return message;
        }

        /// Retires the heap for every process after its metadata failed validation: poisons the
        /// lock, which the caller holds, so every later call in any process reports Abandoned, and sets last error
        /// ProtocolMismatch with `message`.
        void retire(thread::SharedMutexGuard& guard, const char* const message) noexcept
        {
            guard.poison();
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::ProtocolMismatch, message);
        }

        /// Outcome of the allocator check after a lock owner died.
        enum class Recovery : std::uint8_t
        {
            Consistent,
            Inconsistent,

            /// A segment could not be mapped in this process, so it could not be checked.
            CouldNotVerify
        };

        /// A committed segment that could not be mapped, or a segment count that failed validation.
        struct SegmentFailure final
        {
            /// The segment index, or the segment count when `countInvalid`.
            std::size_t index;

            detail::SegmentMapping result;

            /// errno or GetLastError() value when `result` is Failed.
            int error;

            bool countInvalid;
        };

        /// Start of segment `index`, which must be below the geometry's maxSegments.
        void* segmentAddress(const detail::HeapState& state, const std::size_t index) noexcept
        {
            return mpcabi::detail::pointerFromAddress<void>(state.geometry.base +
                                                            (index * state.geometry.segmentBytes));
        }

        /// The shared segment count, read once; above the geometry's maxSegments it is corruption.
        std::size_t loadSegmentCount(const detail::HeapState& state) noexcept
        {
            return static_cast<std::size_t>(state.control->segmentCount.load(std::memory_order_acquire));
        }

        /// True when the record of segment `count` is active, so a segment past the shared count exists. Under the
        /// heap lock, which growth holds from the record to the count, a peer lowered the count: corruption.
        bool segmentPastCount(const detail::HeapState& state, const std::size_t count) noexcept
        {
            return (count < state.control->segments.size()) &&
                   (state.control->segments[count].active.load(std::memory_order_acquire) != 0U);
        }

        /// Throws HeapError(InvalidArgument) unless `base` is a multiple of hostBaseAlignment(), which openers require
        /// of the published base (snapshotGeometry), and a window of `bytes` there ends inside the address space.
        void requireValidBase(const void* const base, const std::size_t bytes)
        {
            const std::uintptr_t address = mpcabi::detail::addressFromPointer(base);
            if (!isMultipleOf(address, hostBaseAlignment()))
            {
                const std::string message =
                    "shared heap base address must be a multiple of " + std::to_string(hostBaseAlignment()) + " bytes";
                throw HeapError{LastErrorCode::InvalidArgument, message.c_str()};
            }
            if (bytes > (std::numeric_limits<std::uintptr_t>::max() - address))
            {
                const std::string message = "shared heap window at " + hexAddress(address) + " of " +
                                            std::to_string(bytes) + " bytes passes the end of the address space";
                throw HeapError{LastErrorCode::InvalidArgument, message.c_str()};
            }
        }

        /// Keeps `access` in `state` for every object of the heap, with a copy of its security descriptor, which the
        /// owner applies again to every segment it adds.
        void keepAccess(detail::HeapState& state, const os::ObjectAccess& access)
        {
            state.access = access;
            if (access.windowsSecurityDescriptor != nullptr)
            {
                state.securityDescriptor = access.windowsSecurityDescriptor;
                state.access.windowsSecurityDescriptor = state.securityDescriptor.c_str();
            }
        }

        /// SharedMemoryOptions that give an object `access`.
        os::SharedMemoryOptions objectOptions(const os::ObjectAccess& access) noexcept
        {
            os::SharedMemoryOptions options{};
            options.access = access;
            return options;
        }

        /// Shared-memory object `name` as messages name it: "Local\<name>" or "Global\<name>" on Windows,
        /// "/dev/shm/<name>" elsewhere.
        std::string objectPath(const char* const name, const os::ObjectNamespace objectNamespace)
        {
#if defined(_WIN32)
            return std::string{(objectNamespace == os::ObjectNamespace::Global) ? "Global\\" : "Local\\"} + name;
#else
            static_cast<void>(objectNamespace);
            return std::string{"/dev/shm/"} + name;
#endif
        }

        /// The HeapError for `error`, which `object` caused, with the message "<object>: <message of error>" (plan
        /// 2.9): a bad name or argument and exhaustion keep their meaning, an object smaller than the heap needs is
        /// ProtocolMismatch, and every other kind is OsError.
        HeapError heapErrorFrom(const os::Error& error, const std::string& object)
        {
            LastErrorCode code = LastErrorCode::OsError;
            switch (error.kind())
            {
            case os::ErrorKind::InvalidName:
                code = LastErrorCode::InvalidName;
                break;
            case os::ErrorKind::InvalidArgument:
                code = LastErrorCode::InvalidArgument;
                break;
            case os::ErrorKind::Exhausted:
                code = LastErrorCode::Exhausted;
                break;
            case os::ErrorKind::SizeMismatch:
                code = LastErrorCode::ProtocolMismatch;
                break;
            case os::ErrorKind::Other:
            case os::ErrorKind::NotFound:
            case os::ErrorKind::AlreadyExists:
            case os::ErrorKind::AccessDenied:
            case os::ErrorKind::AddressUnavailable:
            case os::ErrorKind::Unsupported:
                break;
            }
            const std::string message = object + ": " + error.what();
            return HeapError{code, message.c_str()};
        }

        /// heapErrorFrom for the creation of `object`, an object of heap `name`. A name in use also says why it can
        /// be: Windows keeps a name while any process has the heap open, and an owner that
        /// crashed on Linux leaves its names behind.
        HeapError creationErrorFrom(const os::Error& error, const std::string& object, const char* const name)
        {
            if (error.kind() != os::ErrorKind::AlreadyExists)
            {
                return heapErrorFrom(error, object);
            }
#if defined(_WIN32)
            const std::string reason =
                std::string{"another owner has heap "} + name + ", or a process still has it open";
#else
            const std::string reason = std::string{"another owner has heap "} + name +
                                       ", or one that crashed left it: then remove /dev/shm/" + name + ".heap.*";
#endif
            const std::string message = object + ": " + error.what() + " (" + reason + ")";
            return HeapError{LastErrorCode::OsError, message.c_str()};
        }

        /// Runs the body of a factory and lets only HeapError out: an os::Error by its kind (heapErrorFrom),
        /// std::bad_alloc as Exhausted and anything else as RuntimeError.
        template <typename TBody>
        SharedHeap heapErrorsOnly(const TBody& body)
        {
            try
            {
                return body();
            }
            catch (const HeapError&)
            {
                throw;
            }
            catch (const os::Error& error)
            {
                throw heapErrorFrom(error, "shared heap");
            }
            catch (const std::bad_alloc&)
            {
                throw HeapError{LastErrorCode::Exhausted, "shared heap: out of memory"};
            }
            catch (const std::exception& error)
            {
                throw HeapError{LastErrorCode::RuntimeError, error.what()};
            }
            catch (...)
            {
                throw HeapError{LastErrorCode::RuntimeError, "shared heap: unknown failure"};
            }
        }

        /// Reserves the window of a heap at `base`, or where the operating system chooses when it is null, in
        /// granules of one segment, so every segment view replaces a whole placeholder on Windows.
        os::VirtualAddressWindow reserveWindow(void* const base, const std::size_t bytes,
                                               const std::size_t segmentBytes)
        {
            try
            {
                return (base == nullptr) ? os::VirtualAddressWindow::reserve(bytes, segmentBytes)
                                         : os::VirtualAddressWindow::reserveAt(base, bytes, segmentBytes);
            }
            catch (const os::Error& error)
            {
                throw heapErrorFrom(error, (base == nullptr)
                                               ? std::string{"shared heap window"}
                                               : "shared heap window at " +
                                                     hexAddress(mpcabi::detail::addressFromPointer(base)));
            }
        }

        /// Creates the segment object `name` over the reserved range at `address`.
        os::SharedMemory createSegment(const detail::HeapState& state, const HeapObjectName& name, void* const address)
        {
            try
            {
                return os::SharedMemory::createNewAt(name.c_str(), state.geometry.segmentBytes, address,
                                                     objectOptions(state.access));
            }
            catch (const os::Error& error)
            {
                throw creationErrorFrom(error,
                                        "shared heap segment " + objectPath(name.c_str(), state.access.objectNamespace),
                                        state.name.data());
            }
        }

        /// Maps the control object of heap `name` and checks its header (requireCompatibleHeader) before anything else
        /// of it is read. For a heap whose owner is still creating it, Windows waits on the heap's
        /// initialization gate until `deadline`; POSIX never waits, and only an owner without atomic publication lets
        /// an opener find such a heap.
        os::SharedMemory openControl(const char* const name, const HeapOptions& options,
                                     const std::chrono::steady_clock::time_point deadline)
        {
            const HeapObjectName objectName = controlName(name);
            const std::string object =
                "shared heap control object " + objectPath(objectName.c_str(), options.access.objectNamespace);
            os::SharedMemory controlMemory{};
            try
            {
                // At least the header, which every configuration lays out alike; the mapping covers the whole object.
                controlMemory = os::SharedMemory::openExisting(objectName.c_str(), detail::HeapControlHeaderBytes,
                                                               objectOptions(options.access));
            }
            catch (const os::Error& error)
            {
#if !defined(_WIN32)
                // Without atomic publication the object exists, empty, before its owner sizes it.
                if ((error.kind() == os::ErrorKind::SizeMismatch) && (!os::detail::atomicPublicationAvailable()))
                {
                    throwStillBeingCreated(name);
                }
#endif
                throw heapErrorFrom(error, object);
            }
            const auto& control = *static_cast<const HeapControlBlock*>(controlMemory.data());
            ControlHeader header = snapshotHeader(control);
            if (!isComplete(header, name))
            {
#if defined(_WIN32)
                bool released = false;
                try
                {
                    released = os::detail::InitializationGate::waitForCreator(objectName.c_str(),
                                                                              options.access.objectNamespace, deadline);
                }
                catch (const os::Error& error)
                {
                    throw heapErrorFrom(error, object);
                }
                if (!released)
                {
                    throwStillBeingCreated(name);
                }
                header = snapshotHeader(control);
                if (!isComplete(header, name))
                {
                    const std::string message =
                        std::string{"shared heap "} + name + ": its owner died while creating it";
                    throw HeapError{LastErrorCode::Abandoned, message.c_str()};
                }
#else
                static_cast<void>(deadline);
                // Atomic publication shows a heap only once it is complete, so a zero magic there marks another kind
                // of object, which requireCompatibleHeader reports.
                if ((header.magic != 0U) || (!os::detail::atomicPublicationAvailable()))
                {
                    throwStillBeingCreated(name);
                }
#endif
            }
            requireCompatibleHeader(header, controlMemory.size());
            return controlMemory;
        }

        /// The validated geometry of heap `name`, read from a mapping of its control object that is closed again on
        /// return.
        detail::HeapGeometry readValidatedGeometry(const char* const name, const HeapOptions& options,
                                                   const std::chrono::steady_clock::time_point deadline)
        {
            const os::SharedMemory controlMemory = openControl(name, options, deadline);
            return snapshotGeometry(*static_cast<const HeapControlBlock*>(controlMemory.data()));
        }

        /// Tests only (the HeapTestAccess set...ForTest functions); null in production.
        std::atomic<detail::HeapTestAccess::Pause> gOpenPause{nullptr};
        std::atomic<void*> gOpenPauseContext{nullptr};
        std::atomic<detail::HeapTestAccess::Pause> gCreationPause{nullptr};
        std::atomic<void*> gCreationPauseContext{nullptr};
        std::atomic<detail::HeapTestAccess::Pause> gCreationFailure{nullptr};
        std::atomic<void*> gCreationFailureContext{nullptr};

        /// Opens the heap lock; the lock word is initialized.
        void openLock(detail::HeapState& state)
        {
            const HeapObjectName name = controlName(state.name.data());
            try
            {
                state.lock.emplace(state.control->lock, name.c_str(), 0U, state.access);
            }
            catch (const os::Error& error)
            {
                throw heapErrorFrom(error,
                                    "shared heap lock of " + objectPath(name.c_str(), state.access.objectNamespace));
            }
        }

        /// Registers the window with the validated geometry; before any segment of it is mapped.
        void registerWindow(detail::HeapState& state)
        {
            state.registration = detail::HeapRegistration::create(state.name.data(), *state.control, state.geometry,
                                                                  state.access.objectNamespace, state.owner);
        }

        /// Maps every committed segment and checks the control block and every segment after the previous lock owner
        /// died. Never initializes a segment. CouldNotVerify reports the segment and the error in `failure`.
        Recovery recoverAfterOwnerDeath(detail::HeapState& state, SegmentFailure& failure) noexcept
        {
            const std::size_t count = loadSegmentCount(state);
            if (!controlIsConsistent(*state.control, state.geometry, count))
            {
                return Recovery::Inconsistent;
            }
            for (std::size_t index = 0U; index < count; ++index)
            {
                int error = 0;
                const detail::SegmentMapping mapping = state.registration.ensureMapped(index, error);
                if (mapping == detail::SegmentMapping::Failed)
                {
                    failure = SegmentFailure{index, mapping, error, false};
                    return Recovery::CouldNotVerify;
                }
                if ((mapping != detail::SegmentMapping::Mapped) && (mapping != detail::SegmentMapping::AlreadyMapped))
                {
                    return Recovery::Inconsistent;
                }
                // An opener never initializes a segment here: a missing header is an inconsistency, not a fresh
                // segment.
                if (!segmentIsConsistent(segmentAddress(state, index), state.geometry.segmentBytes, index))
                {
                    return Recovery::Inconsistent;
                }
            }
            return Recovery::Consistent;
        }

        /// Turns the lock result into permission to touch the allocator. After an owner death it checks the allocator
        /// and keeps the heap (markConsistent) or retires it (poison). Sets last error Abandoned and returns false for
        /// a retired heap.
        bool enterLocked(detail::HeapState& state, thread::SharedMutexGuard& guard) noexcept
        {
            switch (guard.result())
            {
            case thread::LockResult::Acquired:
                return true;
            case thread::LockResult::OwnerDied:
            {
                SegmentFailure failure{0U, detail::SegmentMapping::Failed, 0, false};
                switch (recoverAfterOwnerDeath(state, failure))
                {
                case Recovery::Consistent:
                    guard.markConsistent();
                    return true;
                case Recovery::Inconsistent:
                    guard.poison();
                    mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::Abandoned,
                                                 "shared heap retired: a process died inside a heap operation and "
                                                 "left the allocator inconsistent");
                    return false;
                case Recovery::CouldNotVerify:
                    break;
                }
                guard.poison();
                mpcabi::detail::StaticString<256U> message{"shared heap retired: could not verify segment "};
                message.appendUnsigned(static_cast<std::uint64_t>(failure.index));
                message.append(" after a lock owner died: ");
                message.append(detail::systemErrorText(failure.error).c_str());
                mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::Abandoned, message.c_str());
                return false;
            }
            case thread::LockResult::Poisoned:
                break;
            }
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::Abandoned,
                                         "shared heap retired: a process died inside a heap operation, or the heap "
                                         "metadata failed validation");
            return false;
        }

        /// Maps every committed segment that this process has not mapped, and returns the segment count it read in
        /// `count`. False with `failure` set otherwise.
        bool mapCommittedSegments(detail::HeapState& state, std::size_t& count, SegmentFailure& failure) noexcept
        {
            count = loadSegmentCount(state);
            if (count > state.geometry.maxSegments)
            {
                failure = SegmentFailure{count, detail::SegmentMapping::OutOfWindow, 0, true};
                return false;
            }
            for (std::size_t index = 0U; index < count; ++index)
            {
                int error = 0;
                const detail::SegmentMapping mapping = state.registration.ensureMapped(index, error);
                if ((mapping != detail::SegmentMapping::Mapped) && (mapping != detail::SegmentMapping::AlreadyMapped))
                {
                    failure = SegmentFailure{index, mapping, error, false};
                    return false;
                }
            }
            return true;
        }

        /// mapCommittedSegments, throwing HeapError (ProtocolMismatch or OsError) on failure.
        void requireCommittedSegmentsMapped(detail::HeapState& state)
        {
            std::size_t count = 0U;
            SegmentFailure failure{0U, detail::SegmentMapping::Failed, 0, false};
            if (mapCommittedSegments(state, count, failure))
            {
                return;
            }
            const SegmentFailureReport report = describeSegmentFailure(
                failure.index, failure.result, failure.error, failure.countInvalid, state.geometry.maxSegments);
            throw HeapError{report.code, report.message.c_str()};
        }

        /// Sets the last error for a mapping failure: OsError, or ProtocolMismatch for metadata that failed validation.
        void reportSegmentFailure(const detail::HeapState& state, const SegmentFailure& failure) noexcept
        {
            const SegmentFailureReport report = describeSegmentFailure(
                failure.index, failure.result, failure.error, failure.countInvalid, state.geometry.maxSegments);
            mpcabi::detail::setLastError(report.code, report.message.c_str());
        }

        /// Reports a segment that could not be mapped in an operation that holds the heap lock: a segment the
        /// operating system did not map concerns this process only (OsError), while metadata that failed validation
        /// retires the heap (ProtocolMismatch).
        void reportLockedSegmentFailure(const detail::HeapState& state, thread::SharedMutexGuard& guard,
                                        const SegmentFailure& failure) noexcept
        {
            const SegmentFailureReport report = describeSegmentFailure(
                failure.index, failure.result, failure.error, failure.countInvalid, state.geometry.maxSegments);
            if (report.code == LastErrorCode::OsError)
            {
                mpcabi::detail::setLastError(report.code, report.message.c_str());
                return;
            }
            retire(guard, report.message.c_str());
        }

        /// Sets last error `code` with the message "shared heap <name>: <what>".
        void reportHeapFailure(const detail::HeapState& state, const LastErrorCode code,
                               const char* const what) noexcept
        {
            mpcabi::detail::StaticString<256U> message{"shared heap "};
            message.append(state.name.data());
            message.append(": ");
            message.append(what);
            mpcabi::detail::setLastError(code, message.c_str());
        }

        /// Owner only, under the heap lock: creates and maps segment `count`, the next one, and publishes `count` + 1
        /// segments. `count` is the segment count the caller read and validated. False when the heap cannot grow.
        bool growLocked(detail::HeapState& state, const std::size_t count)
        {
            if (!state.owner)
            {
                return false;
            }
            const detail::HeapGeometry& geometry = state.geometry;
            if ((count >= geometry.maxSegments) || multiplicationOverflows(count + 1U, geometry.segmentBytes) ||
                (((count + 1U) * geometry.segmentBytes) > geometry.reservedBytes))
            {
                return false;
            }
            const HeapObjectName name = segmentName(state.name.data(), count);
            void* const address = segmentAddress(state, count);
            // Until the claim ends, no signal handler may run on this thread and wait for the claim.
            const detail::AsyncSignalBlock signals{};
            if (!state.registration.claimForCreate(count))
            {
                throw HeapError{LastErrorCode::RuntimeError, "shared heap segment is mapped before it was created"};
            }
            try
            {
                os::SharedMemory segment = createSegment(state, name, address);
                initializeSegment(segment.data(), segment.size(), count);
                state.registration.adoptCreated(count, segment.release());
            }
            catch (...)
            {
                // The failed creation gave the range back to the window.
                state.registration.abandonCreate(count);
                throw;
            }
            SegmentRecord& record = state.control->segments[count];
            record.index = toU32(count);
            record.bytes = toU64(geometry.segmentBytes);
            record.objectId = toU32(count);
            record.firstPageIndex = firstPageIndexOf(count, geometry.segmentBytes, hostPageBytes());
            record.pageCount = pageCountOf(geometry.segmentBytes, hostPageBytes());
            record.committed.store(1U, std::memory_order_release);
            record.active.store(1U, std::memory_order_release);
            state.control->segmentCount.store(toU32(count + 1U), std::memory_order_release);
            return true;
        }

        /// Allocates from segments `first` to `end` - 1, which this process has mapped; the caller holds the heap lock.
        /// Null when none has room, or when a segment's metadata failed a check, which `failed` then names.
        void* allocateLocked(detail::HeapState& state, const std::size_t first, const std::size_t end,
                             const std::size_t bytes, SegmentScope& failed) noexcept
        {
            for (std::size_t index = first; index < end; ++index)
            {
                SegmentScope scope = segmentScope(segmentAddress(state, index), state.geometry.segmentBytes, index);
                void* const pointer = allocateFromSegment(scope, bytes);
                if (pointer != nullptr)
                {
                    return pointer;
                }
                if (scope.failure != nullptr)
                {
                    failed = scope;
                    return nullptr;
                }
            }
            return nullptr;
        }

        /// Builds a heap in the control block of the control object this process is creating and publishes it: the
        /// header and the geometry, the registration, the lock word, segment 0, then the magic and Ready. The geometry
        /// is the creator's validated one. On failure the control block says Failed and the exception propagates.
        void buildNewHeap(detail::HeapState& state)
        {
            HeapControlBlock& control = *state.control;
            const detail::HeapGeometry& geometry = state.geometry;
            try
            {
                mpcabi::detail::zeroBytes(&control, sizeof(HeapControlBlock));
                new (&control.magic) std::atomic<std::uint64_t>{0U};
                new (&control.initState) std::atomic<std::uint32_t>{stateValue(detail::HeapInitState::Initializing)};
                new (&control.layoutVersion) std::atomic<std::uint32_t>{HeapLayoutVersion};
                control.segmentCapacity = toU32(MaxHeapSegmentCount);
                control.objectNameBytes = toU32(MaxHeapNameBytes);
                control.payloadAlignment = toU32(DefaultAlignment);
                control.controlBytes = toU32(sizeof(HeapControlBlock));
                control.pointerBytes = toU32(sizeof(void*));
                control.reserved0 = 0U;
                control.reserved.fill(0U);
                control.reservedBytes = toU64(geometry.reservedBytes);
                control.segmentBytes = toU64(geometry.segmentBytes);
                control.fixedBaseAddress = static_cast<std::uint64_t>(geometry.base);
                control.fixedAddressRequired = 1U;
                control.pageBytes = toU32(hostPageBytes());
                control.maxSegments = toU32(geometry.maxSegments);
                new (&control.segmentCount) std::atomic<std::uint32_t>{0U};
                for (std::size_t index = 0U; index < control.segments.size(); ++index)
                {
                    SegmentRecord& record = control.segments[index];
                    new (&record.active) std::atomic<std::uint32_t>{0U};
                    record.index = toU32(index);
                    record.bytes = 0U;
                    record.objectId = toU32(index);
                    record.firstPageIndex = 0U;
                    record.pageCount = 0U;
                    new (&record.committed) std::atomic<std::uint32_t>{0U};
                }
                // Before segment 0: a registered userfaultfd range must never hold a shared mapping.
                registerWindow(state);
                thread::initializeSharedMutexWord(control.lock);
                openLock(state);
                // The control block is not published yet, so no other process can take the lock.
                if (!growLocked(state, 0U))
                {
                    throw HeapError{LastErrorCode::RuntimeError, "shared heap failed to create its initial segment"};
                }
                const detail::HeapTestAccess::Pause pause = gCreationPause.load(std::memory_order_acquire);
                if (pause != nullptr)
                {
                    pause(gCreationPauseContext.load(std::memory_order_acquire));
                }
                const detail::HeapTestAccess::Pause failure = gCreationFailure.load(std::memory_order_acquire);
                if (failure != nullptr)
                {
                    control.initState.store(stateValue(detail::HeapInitState::Failed), std::memory_order_release);
                    failure(gCreationFailureContext.load(std::memory_order_acquire));
                    throw HeapError{LastErrorCode::RuntimeError, "shared heap creation failed by a test hook"};
                }
                control.magic.store(HeapControlMagic, std::memory_order_release);
                control.initState.store(stateValue(detail::HeapInitState::Ready), std::memory_order_release);
            }
            catch (...)
            {
                control.initState.store(stateValue(detail::HeapInitState::Failed), std::memory_order_release);
                throw;
            }
        }

        /// createInitialized initializer of a new heap's control object: builds the heap in it (buildNewHeap). A
        /// failure ends the lock handle and the registration, which use the control block, before createInitialized
        /// discards the object.
        void initializeHeap(void* const data, const std::size_t size, void* const context)
        {
            static_cast<void>(size);
            detail::HeapState& state = *static_cast<detail::HeapState*>(context);
            state.control = static_cast<HeapControlBlock*>(data);
            try
            {
                buildNewHeap(state);
            }
            catch (...)
            {
                state.lock.reset();
                state.registration = detail::HeapRegistration{};
                throw;
            }
        }

        /// Creates the control object of a new heap and builds the heap in it (initializeHeap). With atomic
        /// publication (Linux) openers find the heap only once it is complete; Windows openers wait for the
        /// initialization gate, which the caller holds.
        void createControl(detail::HeapState& state)
        {
            const HeapObjectName name = controlName(state.name.data());
            try
            {
                state.controlMemory =
                    os::detail::createInitialized(name.c_str(), sizeof(HeapControlBlock), nullptr,
                                                  objectOptions(state.access), &initializeHeap, &state);
            }
            catch (const os::Error& error)
            {
                // A name taken while the heap was built (atomic publication) is found after initializeHeap returned,
                // with the control block unmapped: the lock handle and the registration end with the state without
                // reading it.
                throw creationErrorFrom(
                    error, "shared heap control object " + objectPath(name.c_str(), state.access.objectNamespace),
                    state.name.data());
            }
        }

        /// Creates and holds the initialization gate of a new heap (Windows; nothing on POSIX) from before its control
        /// object exists until the heap is published or has failed.
        os::detail::InitializationGate holdInitializationGate(const detail::HeapState& state)
        {
            const HeapObjectName name = controlName(state.name.data());
            try
            {
                return os::detail::InitializationGate{name.c_str(), state.access};
            }
            catch (const os::Error& error)
            {
                throw heapErrorFrom(error, "shared heap control object " +
                                               objectPath(name.c_str(), state.access.objectNamespace));
            }
        }
    } // namespace

    SharedHeap::SharedHeap() noexcept : state_{} {}

    SharedHeap::SharedHeap(std::unique_ptr<detail::HeapState> state) noexcept : state_{std::move(state)} {}

    // HeapState's destructor closes the heap in order.
    SharedHeap::~SharedHeap() noexcept = default;

    SharedHeap::SharedHeap(SharedHeap&& other) noexcept = default;

    SharedHeap& SharedHeap::operator=(SharedHeap&& other) noexcept
    {
        if (this != &other)
        {
            // Close this heap completely, in destructor order, before taking the other's.
            state_.reset();
            state_ = std::move(other.state_);
        }
        return *this;
    }

    SharedHeap SharedHeap::create(const char* const name, const std::size_t reservedBytes,
                                  const std::size_t segmentBytes, const std::size_t maxSegments,
                                  const HeapOptions& options)
    {
        return heapErrorsOnly(
            [&]()
            {
                // Every argument is checked before anything is reserved or created.
                requireValidHeapName(name);
                validateCreateParameters(reservedBytes, segmentBytes, maxSegments);
                if (options.fixedBaseAddress != nullptr)
                {
                    requireValidBase(options.fixedBaseAddress, reservedBytes);
                }
                auto state = std::make_unique<detail::HeapState>();
                copyName(state->name, name);
                keepAccess(*state, options.access);
                state->owner = true;
                state->backend = detail::FaultBackendReference::acquire();
                state->window = reserveWindow(options.fixedBaseAddress, reservedBytes, segmentBytes);
                state->geometry = detail::HeapGeometry{mpcabi::detail::addressFromPointer(state->window.base()),
                                                       reservedBytes, segmentBytes, maxSegments};
                // Released when this returns or throws, so after Ready or Failed.
                const os::detail::InitializationGate gate = holdInitializationGate(*state);
                createControl(*state);
                return SharedHeap{std::move(state)};
            });
    }

    SharedHeap SharedHeap::open(const char* const name, const HeapOptions& options)
    {
        return heapErrorsOnly(
            [&]()
            {
                requireValidHeapName(name);
                const std::chrono::steady_clock::time_point deadline = deadlineAfter(options.openTimeout);
                auto state = std::make_unique<detail::HeapState>();
                copyName(state->name, name);
                keepAccess(*state, options.access);
                state->backend = detail::FaultBackendReference::acquire();
                // One snapshot, validated before anything is reserved: the window, the registration and every mapping
                // use only this copy, so they always agree. It comes from a mapping that is closed again
                // before the window is reserved: the operating system places that mapping where it likes, the heap's
                // range included.
                state->geometry = readValidatedGeometry(name, options, deadline);
                if (options.fixedBaseAddress != nullptr)
                {
                    requireBaseAddress(state->geometry, options.fixedBaseAddress);
                }
                state->window = reserveWindow(mpcabi::detail::pointerFromAddress<void>(state->geometry.base),
                                              state->geometry.reservedBytes, state->geometry.segmentBytes);
                const detail::HeapTestAccess::Pause pause = gOpenPause.load(std::memory_order_acquire);
                if (pause != nullptr)
                {
                    pause(gOpenPauseContext.load(std::memory_order_acquire));
                }
                // With the range reserved, this mapping lands outside it. The heap under the name must still have the
                // geometry the window was reserved with.
                state->controlMemory = openControl(name, options, deadline);
                state->control = static_cast<HeapControlBlock*>(state->controlMemory.data());
                requireReservedGeometry(state->geometry, snapshotGeometry(*state->control));
                // Before any segment is mapped: a registered userfaultfd range must never hold a shared mapping.
                registerWindow(*state);
                openLock(*state);
                requireCommittedSegmentsMapped(*state);
                return SharedHeap{std::move(state)};
            });
    }

    void* SharedHeap::malloc(const std::size_t bytes) noexcept
    {
        if (state_ == nullptr)
        {
            mpcabi::detail::setLastError(LastErrorCode::InvalidArgument, "shared heap handle is empty");
            return nullptr;
        }
        detail::HeapState& state = *state_;
        if ((bytes == 0U) || (bytes > maxAllocationBytes()))
        {
            reportHeapFailure(
                state, LastErrorCode::InvalidArgument,
                "an allocation takes 1 to maxAllocationBytes() bytes, which a larger segmentBytes raises");
            return nullptr;
        }
        const std::size_t requested = alignUp(bytes, DefaultAlignment);
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access): a SharedHeap gets its state once the lock is open
        thread::SharedMutexGuard guard{*state.lock};
        if (!enterLocked(state, guard))
        {
            return nullptr;
        }
        // An opener allocates from segments the owner added after this process last mapped them.
        std::size_t count = 0U;
        SegmentFailure failure{0U, detail::SegmentMapping::Failed, 0, false};
        if (!mapCommittedSegments(state, count, failure))
        {
            reportLockedSegmentFailure(state, guard, failure);
            return nullptr;
        }
        if (segmentPastCount(state, count))
        {
            reportLockedSegmentFailure(state, guard,
                                       SegmentFailure{count, detail::SegmentMapping::OutOfWindow, 0, true});
            return nullptr;
        }
        SegmentScope failed{};
        void* pointer = allocateLocked(state, 0U, count, requested, failed);
        try
        {
            while ((pointer == nullptr) && (failed.failure == nullptr) && growLocked(state, count))
            {
                ++count;
                pointer = allocateLocked(state, count - 1U, count, requested, failed);
            }
        }
        catch (const HeapError& error)
        {
            mpcabi::detail::setLastError(error.code(), error.what());
            return nullptr;
        }
        catch (const std::bad_alloc&)
        {
            reportHeapFailure(state, LastErrorCode::Exhausted, "out of memory while adding a segment");
            return nullptr;
        }
        catch (...)
        {
            reportHeapFailure(state, LastErrorCode::RuntimeError, "adding a segment failed");
            return nullptr;
        }
        if (pointer != nullptr)
        {
            return pointer;
        }
        if (failed.failure != nullptr)
        {
            retire(guard, describeCorruption(failed).c_str());
            return nullptr;
        }
        reportHeapFailure(state, LastErrorCode::Exhausted,
                          state.owner ? "no segment has room, and reservedBytes and maxSegments allow no more segments"
                                      : "no segment has room, and only the owner adds segments");
        return nullptr;
    }

    void* SharedHeap::calloc(const std::size_t count, const std::size_t bytes) noexcept
    {
        if ((state_ != nullptr) && (count != 0U) && (bytes > (std::numeric_limits<std::size_t>::max() / count)))
        {
            reportHeapFailure(*state_, LastErrorCode::InvalidArgument, "calloc count times size overflows");
            return nullptr;
        }
        const std::size_t total = count * bytes;
        void* const pointer = malloc(total);
        if (pointer != nullptr)
        {
            mpcabi::detail::zeroBytes(pointer, total);
        }
        return pointer;
    }

    void SharedHeap::free(void* const pointer) noexcept
    {
        static_cast<void>(tryFree(pointer));
    }

    bool SharedHeap::tryFree(void* const pointer) noexcept
    {
        if (pointer == nullptr)
        {
            return true;
        }
        if (state_ == nullptr)
        {
            mpcabi::detail::setLastError(LastErrorCode::InvalidArgument, "shared heap handle is empty");
            return false;
        }
        detail::HeapState& state = *state_;
        const detail::HeapGeometry& geometry = state.geometry;
        const std::uintptr_t address = mpcabi::detail::addressFromPointer(pointer);
        if (!containsAddress(address, geometry.base, geometry.reservedBytes))
        {
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::InvalidArgument,
                                         "shared heap free: the pointer is not in a committed segment of this heap");
            return false;
        }
        const std::size_t index = (address - geometry.base) / geometry.segmentBytes;
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access): a SharedHeap gets its state once the lock is open
        thread::SharedMutexGuard guard{*state.lock};
        if (!enterLocked(state, guard))
        {
            return false;
        }
        const std::size_t count = loadSegmentCount(state);
        if ((count > geometry.maxSegments) || segmentPastCount(state, count))
        {
            reportLockedSegmentFailure(state, guard,
                                       SegmentFailure{count, detail::SegmentMapping::OutOfWindow, 0, true});
            return false;
        }
        if (index >= count)
        {
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::InvalidArgument,
                                         "shared heap free: the pointer is not in a committed segment of this heap");
            return false;
        }
        // A segment the owner added after this process opened the heap, which this process has not touched yet.
        int error = 0;
        const detail::SegmentMapping mapping = state.registration.ensureMapped(index, error);
        if ((mapping != detail::SegmentMapping::Mapped) && (mapping != detail::SegmentMapping::AlreadyMapped))
        {
            reportLockedSegmentFailure(state, guard, SegmentFailure{index, mapping, error, false});
            return false;
        }
        SegmentScope scope = segmentScope(segmentAddress(state, index), geometry.segmentBytes, index);
        const std::uintptr_t segmentStart = geometry.base + (index * geometry.segmentBytes);
        switch (freeInSegment(scope, static_cast<std::uint64_t>(address - segmentStart)))
        {
        case FreeOutcome::Freed:
            return true;
        case FreeOutcome::NotABlock:
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::InvalidArgument,
                                         "shared heap free: the pointer is not the payload of a block");
            return false;
        case FreeOutcome::AlreadyFree:
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::InvalidArgument,
                                         "shared heap free: the block is free already");
            return false;
        case FreeOutcome::Corrupt:
            break;
        }
        retire(guard, describeCorruption(scope).c_str());
        return false;
    }

    bool SharedHeap::refresh() noexcept
    {
        if (state_ == nullptr)
        {
            mpcabi::detail::setLastError(LastErrorCode::InvalidArgument, "shared heap handle is empty");
            return false;
        }
        std::size_t count = 0U;
        SegmentFailure failure{0U, detail::SegmentMapping::Failed, 0, false};
        if (mapCommittedSegments(*state_, count, failure))
        {
            return true;
        }
        reportSegmentFailure(*state_, failure);
        return false;
    }

    bool SharedHeap::valid() const noexcept
    {
        return state_ != nullptr;
    }

    const char* SharedHeap::name() const noexcept
    {
        return (state_ == nullptr) ? "" : state_->name.data();
    }

    std::size_t SharedHeap::reservedBytes() const noexcept
    {
        return (state_ == nullptr) ? 0U : state_->geometry.reservedBytes;
    }

    std::size_t SharedHeap::segmentBytes() const noexcept
    {
        return (state_ == nullptr) ? 0U : state_->geometry.segmentBytes;
    }

    std::size_t SharedHeap::segmentCount() const noexcept
    {
        return (state_ == nullptr) ? 0U : std::min(loadSegmentCount(*state_), segmentCapacity());
    }

    std::size_t SharedHeap::segmentCapacity() const noexcept
    {
        // The geometry holds at most maxSegments whole segments (validateCreateParameters, snapshotGeometry).
        return (state_ == nullptr) ? 0U : (state_->geometry.reservedBytes / state_->geometry.segmentBytes);
    }

    std::size_t SharedHeap::maxAllocationBytes() const noexcept
    {
        // The payload of the single block of an empty segment, a multiple of DefaultAlignment.
        return (state_ == nullptr) ? 0U : (state_->geometry.segmentBytes - FirstBlockOffset - sizeof(BlockHeader));
    }

    bool SharedHeap::ownsStorage() const noexcept
    {
        return (state_ != nullptr) && state_->owner;
    }

    bool SharedHeap::contains(const void* const pointer) const noexcept
    {
        if ((pointer == nullptr) || (state_ == nullptr))
        {
            return false;
        }
        const detail::HeapGeometry& geometry = state_->geometry;
        const std::uintptr_t address = mpcabi::detail::addressFromPointer(pointer);
        if (!containsAddress(address, geometry.base, geometry.reservedBytes))
        {
            return false;
        }
        const std::size_t index = (address - geometry.base) / geometry.segmentBytes;
        if (index >= geometry.maxSegments)
        {
            return false;
        }
        const SegmentRecord& record = state_->control->segments[index];
        return (record.active.load(std::memory_order_acquire) != 0U) &&
               (record.committed.load(std::memory_order_acquire) != 0U);
    }

    void* SharedHeap::fixedBaseAddress() const noexcept
    {
        return (state_ == nullptr) ? nullptr : mpcabi::detail::pointerFromAddress<void>(state_->geometry.base);
    }

    bool SharedHeap::checkInvariants() const noexcept
    {
        if (state_ == nullptr)
        {
            return false;
        }
        const detail::HeapState& state = *state_;
        const std::size_t count = loadSegmentCount(state);
        if (!controlIsConsistent(*state.control, state.geometry, count))
        {
            return false;
        }
        for (std::size_t index = 0U; index < count; ++index)
        {
            if (state.registration.isMapped(index) &&
                (!segmentIsConsistent(segmentAddress(state, index), state.geometry.segmentBytes, index)))
            {
                return false;
            }
        }
        return true;
    }

    ServerHeap::ServerHeap() noexcept : heap_{} {}

    ServerHeap::ServerHeap(const std::string_view name, const std::size_t reservedBytes, const std::size_t segmentBytes,
                           const std::size_t maxSegments, const HeapOptions& options)
        : ServerHeap{std::string{name}.c_str(), reservedBytes, segmentBytes, maxSegments, options}
    {
    }

    ServerHeap::ServerHeap(const char* const name, const std::size_t reservedBytes, const std::size_t segmentBytes,
                           const std::size_t maxSegments, const HeapOptions& options)
        : heap_{SharedHeap::create(name, reservedBytes, segmentBytes, maxSegments, options)}
    {
    }

    void* ServerHeap::malloc(const std::size_t bytes) noexcept
    {
        return heap_.malloc(bytes);
    }

    void* ServerHeap::calloc(const std::size_t count, const std::size_t bytes) noexcept
    {
        return heap_.calloc(count, bytes);
    }

    void ServerHeap::free(void* const pointer) noexcept
    {
        heap_.free(pointer);
    }

    bool ServerHeap::refresh() noexcept
    {
        return heap_.refresh();
    }

    SharedHeap& ServerHeap::heap() noexcept
    {
        return heap_;
    }

    const SharedHeap& ServerHeap::heap() const noexcept
    {
        return heap_;
    }

    ClientHeap::ClientHeap() noexcept : heap_{} {}

    ClientHeap::ClientHeap(const std::string_view name, const HeapOptions& options)
        : ClientHeap{std::string{name}.c_str(), options}
    {
    }

    ClientHeap::ClientHeap(const char* const name, const HeapOptions& options) : heap_{SharedHeap::open(name, options)}
    {
    }

    void* ClientHeap::malloc(const std::size_t bytes) noexcept
    {
        return heap_.malloc(bytes);
    }

    void* ClientHeap::calloc(const std::size_t count, const std::size_t bytes) noexcept
    {
        return heap_.calloc(count, bytes);
    }

    void ClientHeap::free(void* const pointer) noexcept
    {
        heap_.free(pointer);
    }

    bool ClientHeap::refresh() noexcept
    {
        return heap_.refresh();
    }

    SharedHeap& ClientHeap::heap() noexcept
    {
        return heap_;
    }

    const SharedHeap& ClientHeap::heap() const noexcept
    {
        return heap_;
    }

    void* malloc(SharedHeap& heap, const std::size_t bytes) noexcept
    {
        return heap.malloc(bytes);
    }

    void* calloc(SharedHeap& heap, const std::size_t count, const std::size_t bytes) noexcept
    {
        return heap.calloc(count, bytes);
    }

    void free(SharedHeap& heap, void* const pointer) noexcept
    {
        heap.free(pointer);
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap

namespace mpcabi::heap::detail
{
    MPCABI_BEGIN_NAMESPACE

    HeapState::HeapState() noexcept
        : backend{}, window{}, controlMemory{}, control{nullptr}, geometry{}, registration{}, lock{}, owner{false},
          name{}, access{}, securityDescriptor{}
    {
    }

    HeapState::~HeapState() noexcept
    {
        lock.reset();
        // Detaches the window, turns every segment view into an inaccessible reservation and removes the owner's
        // segment names. It ends before the control mapping, whose segment records the fault backends read.
        registration = HeapRegistration{};
        if (controlMemory.ownsName())
        {
            // POSIX: from here on the heap cannot be opened. Windows keeps a name while any process holds a handle.
            controlMemory.unlinkName();
        }
        controlMemory = os::SharedMemory{};
        control = nullptr;
        // Only reservations are left in the window, and releasing it releases them all.
        window = os::VirtualAddressWindow{};
        backend = FaultBackendReference{};
    }

    bool HeapTestAccess::lockAndAbandon(SharedHeap& heap, const bool corrupt) noexcept
    {
        if (heap.state_ == nullptr)
        {
            return false;
        }
        HeapState& state = *heap.state_;
        if (!state.lock.has_value())
        {
            return false;
        }
        const thread::LockResult result = state.lock->lock();
        if (result == thread::LockResult::Poisoned)
        {
            return false;
        }
        if (result == thread::LockResult::OwnerDied)
        {
            state.lock->markConsistent();
        }
        if (corrupt && state.registration.isMapped(0U))
        {
            blockAt(mutableBytes(segmentAddress(state, 0U)), FirstBlockOffset)->magic = 0U;
        }
        return true;
    }

    bool HeapTestAccess::forgetSegmentMapping(SharedHeap& heap, const std::size_t index) noexcept
    {
        return (heap.state_ != nullptr) && heap.state_->registration.forgetForTest(index);
    }

    bool HeapTestAccess::destroySegmentForTest(SharedHeap& heap, const std::size_t index) noexcept
    {
        return (heap.state_ != nullptr) && heap.state_->registration.destroyForTest(index);
    }

    HeapControlBlock& HeapTestAccess::control(SharedHeap& heap) noexcept
    {
        return *heap.state_->control;
    }

    FaultBackendMode HeapTestAccess::faultBackendMode() noexcept
    {
        return activeFaultBackendMode();
    }

    void HeapTestAccess::setOpenPauseForTest(const Pause pause, void* const context) noexcept
    {
        gOpenPauseContext.store(context, std::memory_order_release);
        gOpenPause.store(pause, std::memory_order_release);
    }

    void HeapTestAccess::setCreationPauseForTest(const Pause pause, void* const context) noexcept
    {
        gCreationPauseContext.store(context, std::memory_order_release);
        gCreationPause.store(pause, std::memory_order_release);
    }

    void HeapTestAccess::setCreationFailureForTest(const Pause pause, void* const context) noexcept
    {
        gCreationFailureContext.store(context, std::memory_order_release);
        gCreationFailure.store(pause, std::memory_order_release);
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::heap::detail
