// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements shared_heap.cpp.

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/detail/object_representation.hpp>
#include <mpcabi/detail/static_string.hpp>
#include <mpcabi/heap/detail/layout_access.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <mpcabi/heap/shared_heap.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_initialization.hpp>
#include <new>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace mpcabi::heap
{
    namespace
    {
        /// Aligns a value upward to the requested power-of-two alignment.
        std::size_t alignUp(const std::size_t value, const std::size_t alignment) noexcept
        {
            const std::size_t mask = alignment - 1U;
            return (value + mask) & ~mask;
        }

        /// Returns true when alignment would overflow size_t.
        bool alignUpOverflows(const std::size_t value, const std::size_t alignment) noexcept
        {
            return value > (std::numeric_limits<std::size_t>::max() - (alignment - 1U));
        }

        /// Heap control-block layout version.
        constexpr std::uint32_t HeapLayoutVersion = 1U;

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

        /// Converts an optional pointer to the stored fixed-address representation.
        std::uint64_t fixedBaseAddressValue(const void* const fixedBaseAddress) noexcept
        {
            return static_cast<std::uint64_t>(mpcabi::detail::addressFromPointer(fixedBaseAddress));
        }

        /// Throws when a heap control block uses an unsupported layout version.
        void requireSupportedHeapLayout(const HeapControlBlock& control)
        {
            if (control.layoutVersion.load(std::memory_order_acquire) != HeapLayoutVersion)
            {
                throw HeapError{HeapErrorCode::ProtocolMismatch, "shared heap layout version mismatch"};
            }
        }

        /// Throws when a control block does not publish a usable fixed base address.
        void requirePublishedFixedBaseAddress(const HeapControlBlock& control)
        {
            if ((control.fixedAddressRequired == 0U) || (control.fixedBaseAddress == 0U))
            {
                throw HeapError{HeapErrorCode::ProtocolMismatch,
                                "shared heap does not publish a fixed base address"};
            }
        }

        /// Throws when an existing heap is not mapped at the expected fixed base.
        void requireFixedBaseAddress(const HeapControlBlock& control, const void* const fixedBaseAddress)
        {
            requirePublishedFixedBaseAddress(control);
            if (control.fixedBaseAddress != fixedBaseAddressValue(fixedBaseAddress))
            {
                throw HeapError{HeapErrorCode::ProtocolMismatch, "shared heap fixed base address mismatch"};
            }
        }

        /// Throws when an opener supplied options incompatible with the existing control block.
        void requireMatchingExistingCreateOptions(const HeapControlBlock& control, const std::size_t reservedBytes,
                                                  const std::size_t segmentBytes, const std::size_t maxSegments,
                                                  const void* const fixedBaseAddress)
        {
            requireSupportedHeapLayout(control);
            if ((control.reservedBytes != toU64(reservedBytes)) || (control.segmentBytes != toU64(segmentBytes)) ||
                (control.maxSegments != toU32(maxSegments)))
            {
                throw HeapError{HeapErrorCode::ProtocolMismatch, "shared heap layout parameter mismatch"};
            }
            requireFixedBaseAddress(control, fixedBaseAddress);
        }

        /// Throws when a raw-pointer heap is not fully usable in this process.
        void requireRawPointerHeapReady(const FaultMappingGuard& guard, const SharedHeap& heap,
                                        const char* const backendMessage, const char* const mappingMessage)
        {
            if (!guard.installed())
            {
                throw HeapError{HeapErrorCode::RuntimeError, backendMessage};
            }
            if (!heap.supportsRawPointers())
            {
                throw HeapError{HeapErrorCode::RuntimeError, mappingMessage};
            }
        }

        /// Returns the host virtual-memory page size used by fixed-address heap mappings.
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

        /// Returns true when a value is an exact multiple of a non-zero divisor.
        bool isMultipleOf(const std::size_t value, const std::size_t divisor) noexcept
        {
            return (divisor != 0U) && ((value % divisor) == 0U);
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

        /// Writes a bounded C string into a fixed array.
        void copyName(std::array<char, MaxHeapNameBytes>& target, const char* const source) noexcept
        {
            target.fill('\0');
            if (source == nullptr)
            {
                return;
            }
            std::size_t index = 0U;
            while ((source[index] != '\0') && ((index + 1U) < target.size()))
            {
                target[index] = source[index];
                ++index;
            }
        }

        /// Builds a fixed string from a fixed C string field.
        mpcabi::detail::StaticString<160U>
        staticStringFromName(const std::array<char, MaxHeapNameBytes>& source) noexcept
        {
            mpcabi::detail::StaticString<160U> result{};
            result.append(source.data());
            return result;
        }

        /// Waits for an existing heap control block to finish shared initialization.
        void waitForExistingControlReady(HeapControlBlock& control)
        {
            os::prepareSharedInitializationState(control.initState);
            const auto deadline =
                mpcabi::detail::makeDeadline(std::chrono::milliseconds{os::DefaultInitializationTimeoutMs});
            for (;;)
            {
                const std::uint32_t state = control.initState.load(std::memory_order_acquire);
                if (os::isSharedInitializationReady(state) &&
                    (control.magic.load(std::memory_order_acquire) == HeapControlMagic))
                {
                    return;
                }
                if (os::isSharedInitializationFailed(state))
                {
                    throw HeapError{HeapErrorCode::RuntimeError, "shared heap initialization failed"};
                }
                if (mpcabi::detail::hasDeadlineExpired(deadline))
                {
                    throw HeapError{HeapErrorCode::RuntimeError,
                                    "timeout while waiting for shared heap initialization"};
                }
                mpcabi::detail::sleepBeforeDeadlineRetry(deadline);
            }
        }

        /// Returns the shared-memory name of the control block.
        mpcabi::detail::StaticString<160U> controlName(const char* const name) noexcept
        {
            mpcabi::detail::StaticString<160U> result{};
            result.append(name);
            result.append(".heap.control");
            return result;
        }

        /// Returns the shared-memory name of a segment.
        mpcabi::detail::StaticString<160U> segmentName(const char* const name, const std::size_t index) noexcept
        {
            mpcabi::detail::StaticString<160U> result{};
            result.append(name);
            result.append(".heap.segment.");
            result.appendUnsigned(static_cast<std::uint64_t>(index));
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

        /// Clears bitmap bits when a TLSF-style list becomes empty.
        void clearTlsfBitsIfEmpty(SegmentHeader& segment, const TlsfIndex index) noexcept
        {
            if (segment.freeListHeads[index.first][index.second] == 0U)
            {
                segment.secondLevelBitmap[index.first] &=
                    static_cast<std::uint32_t>(~static_cast<std::uint32_t>(1UL << index.second));
                if (segment.secondLevelBitmap[index.first] == 0U)
                {
                    segment.firstLevelBitmap &=
                        static_cast<std::uint32_t>(~static_cast<std::uint32_t>(1UL << index.first));
                }
            }
        }

        /// Inserts a free block into the segment's TLSF-style segregated free lists.
        void insertFreeBlock(SegmentHeader& segment, unsigned char* const base, BlockHeader& block) noexcept
        {
            const TlsfIndex index = mapSizeToTlsfIndex(static_cast<std::size_t>(block.payloadBytes));
            const std::uint64_t blockOffset = detail::offsetOf(base, block);
            const std::uint64_t oldHead = segment.freeListHeads[index.first][index.second];
            block.previousFreeOffset = 0U;
            block.nextFreeOffset = oldHead;
            block.free = 1U;
            if (oldHead != 0U)
            {
                detail::blockAt(base, oldHead)->previousFreeOffset = blockOffset;
            }
            segment.freeListHeads[index.first][index.second] = blockOffset;
            setTlsfBits(segment, index);
        }

        /// Removes a free block from the segment's TLSF-style segregated free lists.
        void removeFreeBlock(SegmentHeader& segment, unsigned char* const base, BlockHeader& block) noexcept
        {
            const TlsfIndex index = mapSizeToTlsfIndex(static_cast<std::size_t>(block.payloadBytes));
            const std::uint64_t blockOffset = detail::offsetOf(base, block);
            if (block.previousFreeOffset != 0U)
            {
                detail::blockAt(base, block.previousFreeOffset)->nextFreeOffset = block.nextFreeOffset;
            }
            else if (segment.freeListHeads[index.first][index.second] == blockOffset)
            {
                segment.freeListHeads[index.first][index.second] = block.nextFreeOffset;
            }
            if (block.nextFreeOffset != 0U)
            {
                detail::blockAt(base, block.nextFreeOffset)->previousFreeOffset = block.previousFreeOffset;
            }
            block.previousFreeOffset = 0U;
            block.nextFreeOffset = 0U;
            clearTlsfBitsIfEmpty(segment, index);
        }

        /// Finds the first free block with enough payload space.
        BlockHeader* findFreeBlock(SegmentHeader& segment, unsigned char* const base, const std::size_t bytes) noexcept
        {
            const TlsfIndex start = mapSizeToTlsfIndex(bytes);
            for (std::size_t first = start.first; first < TlsfFirstLevelCount; ++first)
            {
                const std::size_t secondStart = (first == start.first) ? start.second : 0U;
                for (std::size_t second = secondStart; second < TlsfSecondLevelCount; ++second)
                {
                    std::uint64_t current = segment.freeListHeads[first][second];
                    while (current != 0U)
                    {
                        BlockHeader* const block = detail::blockAt(base, current);
                        if ((block->magic == HeapBlockMagic) && (block->free != 0U) &&
                            (static_cast<std::size_t>(block->payloadBytes) >= bytes))
                        {
                            return block;
                        }
                        current = block->nextFreeOffset;
                    }
                }
            }
            return nullptr;
        }
    } // namespace

    /// \brief Implements SharedHeap::SharedHeap.
    SharedHeap::SharedHeap() noexcept : name_{}, controlMemory_{}, control_{nullptr}, ownsStorage_{false}, segments_{}
    {
    }

    /// \brief Implements SharedHeap::SharedHeap.
    SharedHeap::SharedHeap(const char* const name, os::SharedMemory controlMemory, HeapControlBlock* const control,
                           const bool ownsStorage) noexcept
        : name_{}, controlMemory_{std::move(controlMemory)}, control_{control}, ownsStorage_{ownsStorage}, segments_{}
    {
        copyName(name_, name);
    }

    /// \brief Implements SharedHeap::SharedHeap.
    SharedHeap::~SharedHeap() noexcept
    {
        if (control_ != nullptr)
        {
            unregisterFaultMappedHeap(*control_);
        }
    }

    /// \brief Implements SharedHeap::SharedHeap.
    SharedHeap::SharedHeap(SharedHeap&& other) noexcept
        : name_{other.name_}, controlMemory_{std::move(other.controlMemory_)}, control_{other.control_},
          ownsStorage_{other.ownsStorage_}, segments_{std::move(other.segments_)}
    {
        other.control_ = nullptr;
        other.ownsStorage_ = false;
    }

    /// \brief Implements SharedHeap assignment operator.
    SharedHeap& SharedHeap::operator=(SharedHeap&& other) noexcept
    {
        if (this != &other)
        {
            if (control_ != nullptr)
            {
                unregisterFaultMappedHeap(*control_);
            }
            name_ = other.name_;
            controlMemory_ = std::move(other.controlMemory_);
            control_ = other.control_;
            ownsStorage_ = other.ownsStorage_;
            segments_ = std::move(other.segments_);
            other.control_ = nullptr;
            other.ownsStorage_ = false;
        }
        return *this;
    }

    /// \brief Implements createNewAt.
    SharedHeap SharedHeap::createNewAt(const std::string_view name, const std::size_t reservedBytes,
                                       const std::size_t segmentBytes, const std::size_t maxSegments,
                                       void* const fixedBaseAddress)
    {
        const std::string ownedName{name};
        return createNewAt(ownedName.c_str(), reservedBytes, segmentBytes, maxSegments, fixedBaseAddress);
    }

    /// \brief Implements createNewAt.
    SharedHeap SharedHeap::createNewAt(const char* const name, const std::size_t reservedBytes,
                                       const std::size_t segmentBytes, const std::size_t maxSegments,
                                       void* const fixedBaseAddress)
    {
        return createAtImpl(name, reservedBytes, segmentBytes, maxSegments, fixedBaseAddress, true);
    }

    /// \brief Implements createOrOpenAt.
    SharedHeap SharedHeap::createOrOpenAt(const std::string_view name, const std::size_t reservedBytes,
                                          const std::size_t segmentBytes, const std::size_t maxSegments,
                                          void* const fixedBaseAddress)
    {
        const std::string ownedName{name};
        return createOrOpenAt(ownedName.c_str(), reservedBytes, segmentBytes, maxSegments, fixedBaseAddress);
    }

    /// \brief Implements createOrOpenAt.
    SharedHeap SharedHeap::createOrOpenAt(const char* const name, const std::size_t reservedBytes,
                                          const std::size_t segmentBytes, const std::size_t maxSegments,
                                          void* const fixedBaseAddress)
    {
        return createAtImpl(name, reservedBytes, segmentBytes, maxSegments, fixedBaseAddress, false);
    }

    /// \brief Implements createAtImpl.
    SharedHeap SharedHeap::createAtImpl(const char* const name, const std::size_t reservedBytes,
                                        const std::size_t segmentBytes, const std::size_t maxSegments,
                                        void* const fixedBaseAddress, const bool createOnly)
    {
        if (!os::isValidObjectName(name))
        {
            throw HeapError{HeapErrorCode::InvalidArgument, "shared heap name is invalid"};
        }
        if (fixedBaseAddress == nullptr)
        {
            throw HeapError{HeapErrorCode::InvalidArgument, "fixed-base heap requires a non-null base address"};
        }
        validateCreateParameters(reservedBytes, segmentBytes, maxSegments);

        os::SharedMemory controlMemory = createOnly
                                             ? os::SharedMemory::createNew(controlName(name).c_str(),
                                                                           sizeof(HeapControlBlock))
                                             : os::SharedMemory::createOrOpen(controlName(name).c_str(),
                                                                               sizeof(HeapControlBlock));
        const bool ownsStorage = createOnly ? true : controlMemory.ownsName();
        auto* const control = static_cast<HeapControlBlock*>(controlMemory.data());
        SharedHeap heap{name, std::move(controlMemory), control, ownsStorage};
        heap.initializeControl(reservedBytes, segmentBytes, maxSegments, fixedBaseAddress);
        heap.activateFaultMappedHeap();
        return heap;
    }

    /// \brief Implements activateFaultMappedHeap.
    void SharedHeap::activateFaultMappedHeap()
    {
        const FaultAddressResolution registration = registerFaultMappedHeap(name_.data(), *control_);
        if (registration == FaultAddressResolution::RegistryFull)
        {
            throw HeapError{HeapErrorCode::Exhausted, "shared heap fault-mapping registry is full"};
        }
        if (registration == FaultAddressResolution::NotInRegisteredHeap)
        {
            throw HeapError{HeapErrorCode::RuntimeError, "shared heap cannot be registered for fault mapping"};
        }
        for (std::size_t index = 0U; index < MaxHeapSegmentCount; ++index)
        {
            if (segments_[index].valid())
            {
                noteFaultMappedSegment(*control_, index);
            }
        }
        refreshMappings();
    }

    /// \brief Implements openExistingServerHeapAt.
    SharedHeap SharedHeap::openExistingServerHeapAt(const std::string_view name, void* const fixedBaseAddress)
    {
        const std::string ownedName{name};
        return openExistingServerHeapAt(ownedName.c_str(), fixedBaseAddress);
    }

    /// \brief Implements fixedLayoutOfExistingServerHeap.
    SharedHeapFixedLayout SharedHeap::fixedLayoutOfExistingServerHeap(const std::string_view name)
    {
        const std::string ownedName{name};
        return fixedLayoutOfExistingServerHeap(ownedName.c_str());
    }

    /// \brief Implements fixedLayoutOfExistingServerHeap.
    SharedHeapFixedLayout SharedHeap::fixedLayoutOfExistingServerHeap(const char* const name)
    {
        if (!os::isValidObjectName(name))
        {
            throw HeapError{HeapErrorCode::InvalidArgument, "shared heap name is invalid"};
        }
        os::SharedMemory controlMemory{};
        try
        {
            controlMemory = os::SharedMemory::openExisting(controlName(name).c_str(), sizeof(HeapControlBlock));
        }
        catch (const std::exception&)
        {
            throw HeapError{HeapErrorCode::OsError, "shared heap does not exist"};
        }
        auto* const control = static_cast<HeapControlBlock*>(controlMemory.data());
        waitForExistingControlReady(*control);
        requireSupportedHeapLayout(*control);
        requirePublishedFixedBaseAddress(*control);
        return SharedHeapFixedLayout{
            mpcabi::detail::pointerFromAddress<void>(static_cast<std::uintptr_t>(control->fixedBaseAddress)),
            static_cast<std::size_t>(control->reservedBytes)};
    }

    /// \brief Implements openExistingServerHeapAt.
    SharedHeap SharedHeap::openExistingServerHeapAt(const char* const name, void* const fixedBaseAddress)
    {
        if (!os::isValidObjectName(name))
        {
            throw HeapError{HeapErrorCode::InvalidArgument, "shared heap name is invalid"};
        }
        if (fixedBaseAddress == nullptr)
        {
            throw HeapError{HeapErrorCode::InvalidArgument, "fixed-base heap requires a non-null base address"};
        }
        os::SharedMemory controlMemory{};
        try
        {
            controlMemory = os::SharedMemory::openExisting(controlName(name).c_str(), sizeof(HeapControlBlock));
        }
        catch (const std::exception&)
        {
            throw HeapError{HeapErrorCode::OsError, "shared heap does not exist"};
        }
        auto* const control = static_cast<HeapControlBlock*>(controlMemory.data());
        waitForExistingControlReady(*control);
        requireSupportedHeapLayout(*control);
        requireFixedBaseAddress(*control, fixedBaseAddress);
        SharedHeap heap{name, std::move(controlMemory), control, false};
        heap.activateFaultMappedHeap();
        return heap;
    }

    /// \brief Implements malloc.
    void* SharedHeap::malloc(const std::size_t bytes)
    {
        if (bytes == 0U)
        {
            return nullptr;
        }
        if (control_ == nullptr)
        {
            throw HeapError{HeapErrorCode::InvalidArgument, "shared heap handle is invalid"};
        }
        if (alignUpOverflows(bytes, DefaultAlignment))
        {
            throw HeapError{HeapErrorCode::InvalidArgument, "malloc size alignment overflow"};
        }
        const std::size_t requested = alignUp(bytes, DefaultAlignment);
        thread::SharedPriorityMutexRef lock{control_->lock};
        thread::SharedPriorityMutexGuard guard{lock};
        refreshMappings();
        void* pointer = allocateLocked(requested);
        if (pointer != nullptr)
        {
            return pointer;
        }
        while (growLocked())
        {
            refreshMappings();
            pointer = allocateLocked(requested);
            if (pointer != nullptr)
            {
                return pointer;
            }
        }
        throw HeapError{HeapErrorCode::Exhausted, "shared heap exhausted"};
    }

    /// \brief Implements calloc.
    void* SharedHeap::calloc(const std::size_t count, const std::size_t bytes)
    {
        if ((count != 0U) && (bytes > (std::numeric_limits<std::size_t>::max() / count)))
        {
            throw HeapError{HeapErrorCode::InvalidArgument, "calloc size overflow"};
        }
        const std::size_t total = count * bytes;
        void* const pointer = malloc(total);
        if (pointer != nullptr)
        {
            mpcabi::detail::zeroBytes(pointer, total);
        }
        return pointer;
    }

    /// \brief Implements free.
    void SharedHeap::free(void* const pointer) noexcept
    {
        if ((pointer == nullptr) || (control_ == nullptr))
        {
            return;
        }
        thread::SharedPriorityMutexRef lock{control_->lock};
        thread::SharedPriorityMutexGuard guard{lock};
        for (std::size_t index = 0U; index < MaxHeapSegmentCount; ++index)
        {
            if (containsInSegment(index, pointer))
            {
                freeInSegment(segments_[index].data(), pointer);
                return;
            }
        }
    }

    /// \brief Implements name.
    const char* SharedHeap::name() const noexcept
    {
        return name_.data();
    }

    /// \brief Implements reservedBytes.
    std::size_t SharedHeap::reservedBytes() const noexcept
    {
        return (control_ == nullptr) ? 0U : static_cast<std::size_t>(control_->reservedBytes);
    }

    /// \brief Implements segmentBytes.
    std::size_t SharedHeap::segmentBytes() const noexcept
    {
        return (control_ == nullptr) ? 0U : static_cast<std::size_t>(control_->segmentBytes);
    }

    /// \brief Implements segmentCount.
    std::size_t SharedHeap::segmentCount() const noexcept
    {
        return (control_ == nullptr) ? 0U
                                     : static_cast<std::size_t>(control_->segmentCount.load(std::memory_order_acquire));
    }

    /// \brief Implements supportsRawPointers.
    bool SharedHeap::supportsRawPointers() const noexcept
    {
        if ((control_ == nullptr) || (control_->fixedAddressRequired == 0U) || (control_->fixedBaseAddress == 0U))
        {
            return false;
        }
        const std::size_t count = static_cast<std::size_t>(control_->segmentCount.load(std::memory_order_acquire));
        if (count == 0U)
        {
            return false;
        }
        for (std::size_t index = 0U; index < count; ++index)
        {
            if (!segments_[index].valid())
            {
                return false;
            }
            if (segments_[index].data() != segmentAddress(index))
            {
                return false;
            }
        }
        return true;
    }

    /// \brief Implements ownsStorage.
    bool SharedHeap::ownsStorage() const noexcept
    {
        return ownsStorage_;
    }

    /// \brief Implements contains.
    bool SharedHeap::contains(const void* const pointer) const noexcept
    {
        if ((pointer == nullptr) || (control_ == nullptr))
        {
            return false;
        }
        for (std::size_t index = 0U; index < MaxHeapSegmentCount; ++index)
        {
            if (containsInSegment(index, pointer))
            {
                return true;
            }
        }
        return false;
    }

    /// \brief Implements fixedBaseAddress.
    void* SharedHeap::fixedBaseAddress() const noexcept
    {
        if ((control_ == nullptr) || (control_->fixedAddressRequired == 0U))
        {
            return nullptr;
        }
        return mpcabi::detail::pointerFromAddress<void>(static_cast<std::uintptr_t>(control_->fixedBaseAddress));
    }

    /// \brief Implements checkInvariants.
    bool SharedHeap::checkInvariants() const noexcept
    {
        if ((control_ == nullptr) || (control_->magic.load(std::memory_order_acquire) != HeapControlMagic))
        {
            return false;
        }
        const std::size_t count = static_cast<std::size_t>(control_->segmentCount.load(std::memory_order_acquire));
        if (count > MaxHeapSegmentCount)
        {
            return false;
        }
        for (std::size_t index = 0U; index < count; ++index)
        {
            if (!segments_[index].valid())
            {
                continue;
            }
            const auto* const base = detail::constBytes(segments_[index].data());
            const auto* const header = static_cast<const SegmentHeader*>(segments_[index].data());
            if ((header->magic != HeapSegmentMagic) || (header->index != toU32(index)) ||
                (header->bytes != toU64(segments_[index].size())) || (header->firstBlockOffset >= header->bytes))
            {
                return false;
            }
            std::uint64_t current = header->firstBlockOffset;
            std::uint64_t previous = 0U;
            std::size_t visited = 0U;
            const std::size_t maximumBlockCount = segments_[index].size() / sizeof(BlockHeader);
            while (current != 0U)
            {
                if ((current + sizeof(BlockHeader)) > segments_[index].size())
                {
                    return false;
                }
                const BlockHeader* const block = detail::blockAt(base, current);
                if ((block == nullptr) || (block->magic != HeapBlockMagic) || (block->previousOffset != previous))
                {
                    return false;
                }
                if ((current + sizeof(BlockHeader) + block->payloadBytes) > segments_[index].size())
                {
                    return false;
                }
                previous = current;
                current = block->nextOffset;
                ++visited;
                if (visited > maximumBlockCount)
                {
                    return false;
                }
            }
        }
        return true;
    }

    /// \brief Implements validateCreateParameters.
    void SharedHeap::validateCreateParameters(const std::size_t reservedBytes, const std::size_t segmentBytes,
                                              const std::size_t maxSegments)
    {
        if ((reservedBytes < MinimumSegmentBytes) || (segmentBytes < MinimumSegmentBytes))
        {
            throw HeapError{HeapErrorCode::InvalidArgument, "shared heap segment size is too small"};
        }
        const std::size_t pageBytes = hostPageBytes();
        if ((!isMultipleOf(reservedBytes, pageBytes)) || (!isMultipleOf(segmentBytes, pageBytes)))
        {
            throw HeapError{HeapErrorCode::InvalidArgument,
                            "shared heap sizes must be multiples of the host page size"};
        }
        if ((maxSegments == 0U) || (maxSegments > MaxHeapSegmentCount))
        {
            throw HeapError{HeapErrorCode::InvalidArgument, "shared heap segment count is outside supported bounds"};
        }
        if (reservedBytes < segmentBytes)
        {
            throw HeapError{HeapErrorCode::InvalidArgument, "shared heap reserved size is smaller than one segment"};
        }
        if (segmentBytes > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()))
        {
            throw HeapError{HeapErrorCode::InvalidArgument,
                            "shared heap segment size exceeds allocator metadata range"};
        }
        if ((reservedBytes / segmentBytes) == 0U)
        {
            throw HeapError{HeapErrorCode::InvalidArgument, "shared heap cannot contain a segment"};
        }
        const bool backedCapacityOverflows = multiplicationOverflows(maxSegments, segmentBytes);
        if ((!backedCapacityOverflows) && (reservedBytes > (maxSegments * segmentBytes)))
        {
            throw HeapError{HeapErrorCode::InvalidArgument,
                            "shared heap reserved size exceeds configured segment capacity"};
        }
    }

    /// \brief Implements initializeControl.
    void SharedHeap::initializeControl(const std::size_t reservedBytes, const std::size_t segmentBytes,
                                       const std::size_t maxSegments, void* const fixedBaseAddress)
    {
        os::prepareSharedInitializationState(control_->initState);
        const os::SharedInitializationRole role =
            os::acquireSharedInitialization(control_->initState, control_->magic, HeapControlMagic);
        if (role == os::SharedInitializationRole::Opener)
        {
            requireMatchingExistingCreateOptions(*control_, reservedBytes, segmentBytes, maxSegments,
                                                 fixedBaseAddress);
            return;
        }
        try
        {
            mpcabi::detail::zeroBytes(control_, sizeof(HeapControlBlock));
            new (&control_->magic) std::atomic<std::uint64_t>{0U};
            os::reconstructSharedInitializationState(control_->initState,
                                                       os::SharedInitializationState::Initializing);
            new (&control_->layoutVersion) std::atomic<std::uint32_t>{HeapLayoutVersion};
            thread::prepareSharedPriorityMutexWordStorage(control_->lock);
            mpcabi::detail::StaticString<160U> lockName{};
            lockName.append(name_.data());
            lockName.append(".heap.lock");
            thread::initializeSharedPriorityMutex(control_->lock, lockName.c_str());
            control_->reservedBytes = toU64(reservedBytes);
            control_->segmentBytes = toU64(segmentBytes);
            control_->fixedBaseAddress = fixedBaseAddressValue(fixedBaseAddress);
            control_->fixedAddressRequired = (fixedBaseAddress != nullptr) ? 1U : 0U;
            control_->pageBytes = toU32(hostPageBytes());
            control_->maxSegments = toU32(maxSegments);
            new (&control_->segmentCount) std::atomic<std::uint32_t>{0U};
            for (std::size_t index = 0U; index < MaxHeapSegmentCount; ++index)
            {
                SegmentRecord& record = control_->segments[index];
                new (&record.active) std::atomic<unsigned int>{0U};
                record.index = toU32(index);
                record.bytes = 0U;
                record.name.fill('\0');
                record.objectId = toU32(index);
                record.firstPageIndex = 0U;
                record.pageCount = 0U;
                new (&record.committed) std::atomic<std::uint32_t>{0U};
            }
            thread::SharedPriorityMutexRef lock{control_->lock};
            thread::SharedPriorityMutexGuard guard{lock};
            if (!growLocked())
            {
                throw HeapError{HeapErrorCode::RuntimeError, "shared heap failed to create its initial segment"};
            }
            control_->magic.store(HeapControlMagic, std::memory_order_release);
            os::publishSharedInitializationReady(control_->initState);
        }
        catch (...)
        {
            os::publishSharedInitializationFailed(control_->initState);
            throw;
        }
    }

    /// \brief Implements segmentAddress.
    void* SharedHeap::segmentAddress(const std::size_t index) const noexcept
    {
        if ((control_ == nullptr) || (control_->fixedAddressRequired == 0U))
        {
            return nullptr;
        }
        const std::size_t segmentBytesValue = static_cast<std::size_t>(control_->segmentBytes);
        const std::uintptr_t base = static_cast<std::uintptr_t>(control_->fixedBaseAddress);
        return mpcabi::detail::pointerFromAddress<void>(base + (index * segmentBytesValue));
    }

    /// \brief Implements refreshMappings.
    void SharedHeap::refreshMappings()
    {
        if (control_ == nullptr)
        {
            return;
        }
        const std::size_t count = static_cast<std::size_t>(control_->segmentCount.load(std::memory_order_acquire));
        for (std::size_t index = 0U; index < count; ++index)
        {
            if (!segments_[index].valid())
            {
                const SegmentRecord& record = control_->segments[index];
                if (record.active.load(std::memory_order_acquire) != 0U)
                {
                    const auto name = staticStringFromName(record.name);
                    segments_[index] = os::SharedMemory::openExistingAt(
                        name.c_str(), static_cast<std::size_t>(record.bytes), segmentAddress(index));
                    initializeSegment(segments_[index].data(), segments_[index].size(), index);
                    noteFaultMappedSegment(*control_, index);
                }
            }
        }
    }

    /// \brief Implements growLocked.
    bool SharedHeap::growLocked()
    {
        if (!ownsStorage_)
        {
            return false;
        }
        const std::size_t count = static_cast<std::size_t>(control_->segmentCount.load(std::memory_order_acquire));
        const std::size_t maxSegments = static_cast<std::size_t>(control_->maxSegments);
        const std::size_t segmentBytesValue = static_cast<std::size_t>(control_->segmentBytes);
        const std::size_t reservedBytesValue = static_cast<std::size_t>(control_->reservedBytes);
        if (control_->pageBytes == 0U)
        {
            control_->pageBytes = toU32(hostPageBytes());
        }
        if ((count >= maxSegments) || multiplicationOverflows(count + 1U, segmentBytesValue) ||
            (((count + 1U) * segmentBytesValue) > reservedBytesValue))
        {
            return false;
        }
        const auto name = segmentName(name_.data(), count);
        os::SharedMemory segment =
            os::SharedMemory::createNewAt(name.c_str(), segmentBytesValue, segmentAddress(count));
        initializeSegment(segment.data(), segment.size(), count);
        SegmentRecord& record = control_->segments[count];
        record.index = toU32(count);
        record.bytes = toU64(segmentBytesValue);
        copyName(record.name, name.c_str());
        record.objectId = toU32(count);
        record.firstPageIndex =
            firstPageIndexOf(count, segmentBytesValue, static_cast<std::size_t>(control_->pageBytes));
        record.pageCount = pageCountOf(segmentBytesValue, static_cast<std::size_t>(control_->pageBytes));
        record.committed.store(1U, std::memory_order_release);
        record.active.store(1U, std::memory_order_release);
        segments_[count] = std::move(segment);
        noteFaultMappedSegment(*control_, count);
        control_->segmentCount.store(toU32(count + 1U), std::memory_order_release);
        return true;
    }

    /// \brief Implements initializeSegment.
    void SharedHeap::initializeSegment(void* const data, const std::size_t bytes, const std::size_t index) noexcept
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
        const std::size_t firstBlockOffset = alignUp(sizeof(SegmentHeader), DefaultAlignment);
        header->magic = HeapSegmentMagic;
        header->index = toU32(index);
        header->reserved = 0U;
        header->bytes = toU64(bytes);
        const std::size_t pageBytes = hostPageBytes();
        header->firstPageIndex = firstPageIndexOf(index, bytes, pageBytes);
        header->pageCount = pageCountOf(bytes, pageBytes);
        header->firstBlockOffset = toU64(firstBlockOffset);
        header->firstLevelBitmap = 0U;
        for (std::uint32_t& bitmap : header->secondLevelBitmap)
        {
            bitmap = 0U;
        }
        for (auto& row : header->freeListHeads)
        {
            row.fill(0U);
        }
        auto* const block = detail::blockFromOffset(detail::mutableBytes(data), firstBlockOffset);
        block->magic = HeapBlockMagic;
        block->payloadBytes = toU64(bytes - firstBlockOffset - sizeof(BlockHeader));
        block->previousOffset = 0U;
        block->nextOffset = 0U;
        block->previousFreeOffset = 0U;
        block->nextFreeOffset = 0U;
        block->free = 1U;
        block->reserved = 0U;
        insertFreeBlock(*header, detail::mutableBytes(data), *block);
    }

    /// \brief Implements allocateLocked.
    void* SharedHeap::allocateLocked(const std::size_t bytes) noexcept
    {
        for (std::size_t index = 0U; index < MaxHeapSegmentCount; ++index)
        {
            if (segments_[index].valid())
            {
                void* const pointer = allocateFromSegment(segments_[index].data(), bytes);
                if (pointer != nullptr)
                {
                    return pointer;
                }
            }
        }
        return nullptr;
    }

    /// \brief Implements allocateFromSegment.
    void* SharedHeap::allocateFromSegment(void* const data, const std::size_t bytes) noexcept
    {
        if (data == nullptr)
        {
            return nullptr;
        }
        auto* const segment = static_cast<SegmentHeader*>(data);
        if (segment->magic != HeapSegmentMagic)
        {
            return nullptr;
        }
        auto* const base = detail::mutableBytes(data);
        BlockHeader* const block = findFreeBlock(*segment, base, bytes);
        if (block == nullptr)
        {
            return nullptr;
        }
        removeFreeBlock(*segment, base, *block);
        splitBlock(base, *block, bytes);
        block->free = 0U;
        return detail::payloadAfter(*block);
    }

    /// \brief Implements freeInSegment.
    void SharedHeap::freeInSegment(void* const data, void* const pointer) noexcept
    {
        if ((data == nullptr) || (pointer == nullptr))
        {
            return;
        }
        auto* const segment = static_cast<SegmentHeader*>(data);
        auto* const base = detail::mutableBytes(data);
        auto* const block = detail::blockBeforePayload(pointer);
        if ((segment->magic != HeapSegmentMagic) || (block->magic != HeapBlockMagic) ||
            (detail::payloadAfter(*block) != pointer) || (block->free != 0U))
        {
            return;
        }
        block->free = 1U;
        BlockHeader& merged = coalesce(base, *block);
        insertFreeBlock(*segment, base, merged);
    }

    /// \brief Implements splitBlock.
    void SharedHeap::splitBlock(unsigned char* const base, BlockHeader& block,
                                const std::size_t requestedBytes) noexcept
    {
        const std::size_t currentBytes = static_cast<std::size_t>(block.payloadBytes);
        const std::size_t minimumTail = sizeof(BlockHeader) + DefaultAlignment;
        if (currentBytes <= (requestedBytes + minimumTail))
        {
            return;
        }
        auto* const segment = detail::segmentAt(base);
        auto* const blockAddress = detail::mutableBytes(static_cast<void*>(&block));
        const std::size_t blockOffset = static_cast<std::size_t>(blockAddress - base);
        const std::size_t newBlockOffset = blockOffset + sizeof(BlockHeader) + requestedBytes;
        auto* const newBlock = detail::blockFromOffset(base, newBlockOffset);
        newBlock->magic = HeapBlockMagic;
        newBlock->payloadBytes = toU64(currentBytes - requestedBytes - sizeof(BlockHeader));
        newBlock->previousOffset = toU64(blockOffset);
        newBlock->nextOffset = block.nextOffset;
        newBlock->previousFreeOffset = 0U;
        newBlock->nextFreeOffset = 0U;
        newBlock->free = 1U;
        newBlock->reserved = 0U;
        if (block.nextOffset != 0U)
        {
            auto* const oldNext = detail::blockAt(base, block.nextOffset);
            oldNext->previousOffset = toU64(newBlockOffset);
        }
        block.payloadBytes = toU64(requestedBytes);
        block.nextOffset = toU64(newBlockOffset);
        insertFreeBlock(*segment, base, *newBlock);
    }

    /// \brief Implements coalesce.
    BlockHeader& SharedHeap::coalesce(unsigned char* const base, BlockHeader& block) noexcept
    {
        auto* const segment = detail::segmentAt(base);
        BlockHeader* current = &block;
        if (current->nextOffset != 0U)
        {
            auto* const next = detail::blockAt(base, current->nextOffset);
            if ((next->magic == HeapBlockMagic) && (next->free != 0U))
            {
                removeFreeBlock(*segment, base, *next);
                current->payloadBytes += sizeof(BlockHeader) + next->payloadBytes;
                current->nextOffset = next->nextOffset;
                if (next->nextOffset != 0U)
                {
                    auto* const afterNext = detail::blockAt(base, next->nextOffset);
                    afterNext->previousOffset = detail::offsetOf(base, *current);
                }
            }
        }
        if (current->previousOffset != 0U)
        {
            auto* const previous = detail::blockAt(base, current->previousOffset);
            if ((previous->magic == HeapBlockMagic) && (previous->free != 0U))
            {
                removeFreeBlock(*segment, base, *previous);
                previous->payloadBytes += sizeof(BlockHeader) + current->payloadBytes;
                previous->nextOffset = current->nextOffset;
                if (current->nextOffset != 0U)
                {
                    auto* const next = detail::blockAt(base, current->nextOffset);
                    next->previousOffset = current->previousOffset;
                }
                current = previous;
            }
        }
        current->previousFreeOffset = 0U;
        current->nextFreeOffset = 0U;
        current->free = 1U;
        return *current;
    }

    /// \brief Implements containsInSegment.
    bool SharedHeap::containsInSegment(const std::size_t index, const void* const pointer) const noexcept
    {
        if ((index >= MaxHeapSegmentCount) || (!segments_[index].valid()) || (pointer == nullptr))
        {
            return false;
        }
        const auto* const base = detail::constBytes(segments_[index].data());
        const auto* const end = base + segments_[index].size();
        const auto* const current = detail::constBytes(pointer);
        return (current >= base) && (current < end);
    }

    /// \brief Implements ServerHeap::ServerHeap.
    ServerHeap::ServerHeap() noexcept : window_{}, faultMapping_{}, heap_{} {}

    /// \brief Implements ServerHeap::ServerHeap.
    ServerHeap::ServerHeap(const std::string_view name, const std::size_t reservedBytes, const std::size_t segmentBytes,
                           const std::size_t maxSegments)
        : ServerHeap{std::string{name}.c_str(), reservedBytes, segmentBytes, maxSegments}
    {
    }

    /// \brief Implements ServerHeap::ServerHeap.
    ServerHeap::ServerHeap(const char* const name, const std::size_t reservedBytes, const std::size_t segmentBytes,
                           const std::size_t maxSegments)
        : window_{os::VirtualAddressWindow::reserve(reservedBytes)}, faultMapping_{},
          heap_{SharedHeap::createNewAt(name, reservedBytes, segmentBytes, maxSegments, window_.base())}
    {
        faultMapping_ = FaultMappingGuard{};
        requireRawPointerHeapReady(faultMapping_, heap_, "server heap fault mapping backend unavailable",
                                   "server heap raw-pointer mapping failed");
    }

    /// \brief Implements malloc.
    void* ServerHeap::malloc(const std::size_t bytes)
    {
        return heap_.malloc(bytes);
    }

    /// \brief Implements calloc.
    void* ServerHeap::calloc(const std::size_t count, const std::size_t bytes)
    {
        return heap_.calloc(count, bytes);
    }

    /// \brief Implements free.
    void ServerHeap::free(void* const pointer) noexcept
    {
        heap_.free(pointer);
    }

    /// \brief Implements heap.
    SharedHeap& ServerHeap::heap() noexcept
    {
        return heap_;
    }

    /// \brief Implements heap.
    const SharedHeap& ServerHeap::heap() const noexcept
    {
        return heap_;
    }

    /// \brief Implements ClientHeap::ClientHeap.
    ClientHeap::ClientHeap() noexcept : window_{}, faultMapping_{}, heap_{} {}

    /// \brief Implements ClientHeap::ClientHeap.
    ClientHeap::ClientHeap(const std::string_view name) : ClientHeap{std::string{name}.c_str()} {}

    /// \brief Implements ClientHeap::ClientHeap.
    ClientHeap::ClientHeap(const char* const name) : window_{}, faultMapping_{}, heap_{}
    {
        const SharedHeapFixedLayout layout = SharedHeap::fixedLayoutOfExistingServerHeap(name);
        window_ = os::VirtualAddressWindow::reserveAt(layout.baseAddress, layout.reservedBytes);
        heap_ = SharedHeap::openExistingServerHeapAt(name, window_.base());
        faultMapping_ = FaultMappingGuard{};
        requireRawPointerHeapReady(faultMapping_, heap_, "client heap fault mapping backend unavailable",
                                   "client heap raw-pointer mapping failed");
    }

    /// \brief Implements malloc.
    void* ClientHeap::malloc(const std::size_t bytes)
    {
        return heap_.malloc(bytes);
    }

    /// \brief Implements calloc.
    void* ClientHeap::calloc(const std::size_t count, const std::size_t bytes)
    {
        return heap_.calloc(count, bytes);
    }

    /// \brief Implements free.
    void ClientHeap::free(void* const pointer) noexcept
    {
        heap_.free(pointer);
    }

    /// \brief Implements heap.
    SharedHeap& ClientHeap::heap() noexcept
    {
        return heap_;
    }

    /// \brief Implements heap.
    const SharedHeap& ClientHeap::heap() const noexcept
    {
        return heap_;
    }

    /// \brief Implements malloc.
    void* malloc(SharedHeap& heap, const std::size_t bytes)
    {
        return heap.malloc(bytes);
    }

    /// \brief Implements calloc.
    void* calloc(SharedHeap& heap, const std::size_t count, const std::size_t bytes)
    {
        return heap.calloc(count, bytes);
    }

    /// \brief Implements free.
    void free(SharedHeap& heap, void* const pointer) noexcept
    {
        heap.free(pointer);
    }

} // namespace mpcabi::heap
