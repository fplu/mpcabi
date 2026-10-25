// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Layouts of the transport's shared objects (the listener, the connection control blocks and the links) and their
/// constants. Every field has a fixed width, every atomic is a lock-free std::atomic<std::uint32_t>, and every offset
/// and stride is a multiple of 64. An opener copies the plain ...Fields structs after the acquire load of
/// ObjectHeader::magic, validates the copy and never reads layout fields from shared memory again.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/thread/wait_word.hpp>
#include <type_traits>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

#if defined(_MSC_VER)
    // The cache-line alignment below pads several structs on purpose; MSVC C4324 reports that padding.
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

    static_assert(std::atomic<std::uint32_t>::is_always_lock_free, "shared words need lock-free atomics");
    static_assert((sizeof(std::atomic<std::uint32_t>) == 4U) && (alignof(std::atomic<std::uint32_t>) == 4U),
                  "a shared atomic must be a plain aligned 32-bit word");
    static_assert(sizeof(thread::SharedWaitWord) == 16U, "a wait word takes 16 bytes of a shared layout");

    /// Rounds `bytes` up to a multiple of 64, the granularity of every offset in the shared layouts.
    constexpr std::uint64_t roundUp64(const std::uint64_t bytes) noexcept
    {
        return (bytes + 63U) & ~std::uint64_t{63U};
    }

    // ---------------------------------------------------------------------------------------------------------------
    // Common header

    /// ObjectHeader::magic of every published transport object ("MPO1").
    constexpr std::uint32_t ObjectMagic = 0x4D504F31U;

    enum class ObjectKind : std::uint32_t
    {
        Listener = 1U,
        ControlBlock = 2U,
        Link = 3U
    };

    /// FNV-1a step over the eight bytes of `value`.
    constexpr std::uint32_t mixLayoutValue(std::uint32_t hash, const std::uint64_t value) noexcept
    {
        for (unsigned int shift = 0U; shift < 64U; shift += 8U)
        {
            hash ^= static_cast<std::uint32_t>((value >> shift) & 0xFFU);
            hash *= 16777619U;
        }
        return hash;
    }

    /// Sizes and alignments of the C++ data model. Call payloads carry pointers and sizes, so peers of different
    /// data models must not read each other's.
    struct DataModel final
    {
        std::uint64_t pointerBytes;
        std::uint64_t sizeBytes;
        std::uint64_t uint64Alignment;
        std::uint64_t maxAlignment;
    };

    /// Data model of this build.
    constexpr DataModel NativeDataModel{sizeof(void*), sizeof(std::size_t), alignof(std::uint64_t),
                                        alignof(std::max_align_t)};

    /// Revision of the layouts in this header; a change to one of them bumps it.
    constexpr std::uint32_t LayoutRevision = 1U;

    /// The abiMarker of a build with the data model `model`.
    constexpr std::uint32_t abiMarkerFor(const DataModel& model) noexcept
    {
        std::uint32_t hash = 2166136261U;
        hash = mixLayoutValue(hash, model.pointerBytes);
        hash = mixLayoutValue(hash, model.sizeBytes);
        hash = mixLayoutValue(hash, model.uint64Alignment);
        hash = mixLayoutValue(hash, model.maxAlignment);
        return mixLayoutValue(hash, LayoutRevision);
    }

    /// ObjectFields::abiMarker of every transport object of this build: a hash of the data model and LayoutRevision.
    /// Peers of different data models, for example a 32-bit and a 64-bit build of the same tree, refuse each other. The
    /// wire limits are compared one by one instead, so that a mismatch names the option.
    constexpr std::uint32_t TransportAbiMarker = abiMarkerFor(NativeDataModel);

    /// What every transport object says about itself. Written by the creator before it publishes magic.
    struct ObjectFields final
    {
        std::uint32_t kind;            // ObjectKind
        std::uint32_t protocolVersion; // ProtocolVersion
        std::uint32_t abiMarker;       // TransportAbiMarker
        std::uint32_t headerBytes;     // offset of the kind-specific body; a multiple of 64
        std::uint64_t totalBytes;      // exact object size; at most the mapped size
        std::uint64_t nonce;           // instance nonce of the server; never 0
        std::uint32_t connectionId;    // control blocks and links; 0 for the listener
        std::uint32_t reserved0;
        std::uint64_t reserved1;
    };
    static_assert(sizeof(ObjectFields) == 48U, "ObjectFields is part of the shared layouts");

    struct alignas(64) ObjectHeader final
    {
        /// ObjectMagic once the creator published the object; 0 while it is being created or taken over. Only ever
        /// accessed atomically. The creator release-stores it last; openers load it with acquire before they copy the
        /// fields.
        std::atomic<std::uint32_t> magic;
        std::uint32_t reserved0;
        std::uint64_t reserved1;
        ObjectFields fields;
    };
    static_assert((sizeof(ObjectHeader) == 64U) && (alignof(ObjectHeader) == 64U), "one cache line");

    static_assert(sizeof(ProcessRecord) == 24U, "ProcessRecord is part of the shared layouts");

    /// One waited word on its own cache line.
    struct alignas(64) WordLine final
    {
        thread::SharedWaitWord word;
    };

    /// One counter on its own cache line.
    struct alignas(64) CounterLine final
    {
        std::atomic<std::uint32_t> value;
    };
    static_assert((sizeof(WordLine) == 64U) && (sizeof(CounterLine) == 64U), "one cache line each");

    // ---------------------------------------------------------------------------------------------------------------
    // Slot words of the listener and of the link-request arrays: (sequence << 8) | state

    /// State bits of a slot word.
    constexpr std::uint32_t SlotStateMask = 0xFFU;

    /// The sequence takes the upper 24 bits of a slot word.
    constexpr std::uint32_t SlotSequenceMask = 0x00FFFFFFU;

    constexpr std::uint32_t makeSlotWord(const std::uint32_t sequence, const std::uint32_t state) noexcept
    {
        return ((sequence & SlotSequenceMask) << 8U) | (state & SlotStateMask);
    }

    constexpr std::uint32_t slotSequence(const std::uint32_t word) noexcept
    {
        return word >> 8U;
    }

    constexpr std::uint32_t slotState(const std::uint32_t word) noexcept
    {
        return word & SlotStateMask;
    }

    /// The sequence after `sequence`; it wraps within 24 bits.
    constexpr std::uint32_t nextSlotSequence(const std::uint32_t sequence) noexcept
    {
        return (sequence + 1U) & SlotSequenceMask;
    }

    // ---------------------------------------------------------------------------------------------------------------
    // Listener: <endpoint>.l, ListenerBytes

    /// Connect slots of a listener: the connect requests it holds at once. Established connections are not limited by
    /// it.
    constexpr std::uint32_t ListenerSlotCount = 64U;

    /// State of a listener slot word. The sequence advances on every claim (Free to Claimed) and on every reclaim
    /// (to Free).
    enum class ListenerSlotState : std::uint32_t
    {
        Free = 0U,
        Claimed = 1U,
        Requested = 2U,
        Creating = 3U,
        Accepted = 4U,
        Rejected = 5U,
        Cancelled = 6U,
        Revoked = 7U
    };

    constexpr std::uint32_t listenerSlotWord(const std::uint32_t sequence, const ListenerSlotState state) noexcept
    {
        return makeSlotWord(sequence, static_cast<std::uint32_t>(state));
    }

    /// Why the accept thread rejected a connect request (ListenerResult::rejectReason).
    enum class ConnectRejectReason : std::uint32_t
    {
        None = 0U,
        Stopping = 1U,
        StackBound = 2U,
        ConnectionLimit = 3U,
        ObjectCreation = 4U,
        ThreadStart = 5U,
        InvalidRequest = 6U,
        HandlerRefused = 7U
    };

    /// Highest ConnectRejectReason value.
    constexpr std::uint32_t MaxConnectRejectReason = static_cast<std::uint32_t>(ConnectRejectReason::HandlerRefused);

    /// Written by the claimant between Claimed and Requested.
    struct ListenerRequest final
    {
        ProcessRecord client;
        std::uint32_t clientStackBound; // the client's MaxStackBytes, so the server can reject early (StackBound)
        std::uint32_t reserved;
    };

    /// Written by the accept thread before Accepted or Rejected.
    struct ListenerResult final
    {
        std::uint32_t connectionId;
        std::uint32_t rejectReason; // ConnectRejectReason
        std::uint64_t reserved;
    };

    struct alignas(64) ListenerSlot final
    {
        /// The slot word (listenerSlotWord). Only the claimant sleeps on it, only while it holds its claimant token.
        thread::SharedWaitWord word; // 0
        ListenerRequest request;     // 16
        ListenerResult result;       // 48
    };
    static_assert(sizeof(ListenerSlot) == 64U, "one cache line per listener slot");

    struct ListenerFields final
    {
        std::uint32_t slotCount;   // ListenerSlotCount
        std::uint32_t slotsOffset; // sizeof(ListenerHeader)
        ProcessRecord owner;       // the server that published the object; for diagnostics only
        std::array<std::uint64_t, 4> reserved;
    };
    static_assert(sizeof(ListenerFields) == 64U, "ListenerFields is part of the shared layouts");

    struct alignas(64) ListenerHeader final
    {
        ObjectHeader object;   // 0
        ListenerFields fields; // 64

        /// Eventcount rung by claims, requests, cancels and full-listener failures; only the accept thread sleeps.
        WordLine doorbell; // 128
    };
    static_assert(sizeof(ListenerHeader) == 192U, "the listener slots start at 192");

    /// Size of a listener object: the header, then the slots.
    constexpr std::size_t ListenerBytes = sizeof(ListenerHeader) + (ListenerSlotCount * sizeof(ListenerSlot));
    static_assert(ListenerBytes == 4288U, "the listener layout is part of the protocol: 4288 bytes");

    // ---------------------------------------------------------------------------------------------------------------
    // Connection control block: <endpoint>.<nonce>.k<connectionId>

    enum class AttachState : std::uint32_t
    {
        Pending = 0U,
        Attached = 1U,
        Abandoned = 2U
    };

    /// Bit 0 of the server and client doorbells: the client (serverDoorbell) or the server (clientDoorbell) closed.
    constexpr std::uint32_t DoorbellClosed = 1U;

    /// What ringing adds to a doorbell; it wraps without touching DoorbellClosed.
    constexpr std::uint32_t DoorbellRing = 2U;

    /// Values that shape the messages, compared one by one at connect so that a mismatch names the option.
    struct WireValues final
    {
        std::uint32_t maxFunctionNameBytes;        // MPCABI_MAX_FUNCTION_NAME_BYTES
        std::uint32_t maxCallbackTypeNameBytes;    // MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES
        std::uint32_t maxCallbackPointerCopyCount; // MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT
        std::uint32_t maxObjectNameBytes;          // MPCABI_MAX_OBJECT_NAME_BYTES
        std::uint32_t errorTextBytes;              // ErrorTextBytes
        std::uint32_t messageHeaderBytes;          // sizeof(MessageHeader)
    };
    static_assert(sizeof(WireValues) == 24U, "WireValues is part of the shared layouts");

    struct ControlBlockFields final
    {
        WireValues wire;                             // 0
        std::uint32_t stackBytes;                    // 24: a multiple of 64, at least 64
        std::uint32_t mailboxBytes;                  // 28: mailboxBytesFor(stackBytes)
        std::uint64_t linkBytes;                     // 32: linkBytesFor(stackBytes)
        std::uint32_t maxLinksPerDirection;          // 40: 1..65535
        std::uint32_t releaseCapacity;               // 44: ReleaseCapacity
        std::array<std::uint32_t, 2> requestsOffset; // 48: [0] client-initiated (call links), [1] callback links
        std::uint32_t releaseOffset;                 // 56
        std::uint32_t reserved0;                     // 60
        ProcessRecord server;                        // 64
        std::array<std::uint64_t, 5> reserved1;      // 88
    };
    static_assert(sizeof(ControlBlockFields) == 128U, "ControlBlockFields is part of the shared layouts");

    struct alignas(64) AttachLine final
    {
        std::atomic<std::uint32_t> state;          // AttachState
        std::atomic<std::uint32_t> callbacksReady; // 0 or 1, set by the client
        ProcessRecord client;                      // written by the client before its attach CAS
        std::array<std::uint64_t, 4> reserved;
    };
    static_assert(sizeof(AttachLine) == 64U, "one cache line");

    struct alignas(64) ControlBlockHeader final
    {
        ObjectHeader object;       // 0: object.fields.connectionId is set
        ControlBlockFields fields; // 64
        AttachLine attach;         // 192

        /// Eventcount of the server watcher N; the client rings it. Bit 0: the client closed.
        WordLine serverDoorbell; // 256

        /// Eventcount of the client watcher M; the server rings it. Bit 0: the server closed.
        WordLine clientDoorbell; // 320

        CounterLine releaseHead; // 384: written by N
        CounterLine releaseTail; // 448: written by the client process

        /// A client that posts to a full release ring sleeps on it.
        WordLine releaseSpace; // 512
    };
    static_assert(sizeof(ControlBlockHeader) == 576U, "the request arrays start at 576");

    /// State of a link-request slot word. The sequence advances on Free to Reserved.
    enum class RequestState : std::uint32_t
    {
        Free = 0U,
        Reserved = 1U,
        Requested = 2U,
        Claimed = 3U,
        Done = 4U,
        Rejected = 5U,
        Abandoned = 6U
    };

    constexpr std::uint32_t requestSlotWord(const std::uint32_t sequence, const RequestState state) noexcept
    {
        return makeSlotWord(sequence, static_cast<std::uint32_t>(state));
    }

    enum class LinkKind : std::uint32_t
    {
        Call = 1U,
        Callback = 2U
    };

    /// Why the responder side rejected a link request (LinkRequestOutcome::rejectReason).
    enum class LinkRejectReason : std::uint32_t
    {
        None = 0U,
        Stopping = 1U,
        ResponderLimit = 2U,
        ThreadStart = 3U,
        ObjectCreation = 4U,
        InvalidRequest = 5U,
        CallbacksNotReady = 6U,
        Closing = 7U,
        SerialsExhausted = 8U
    };

    /// Highest LinkRejectReason value.
    constexpr std::uint32_t MaxLinkRejectReason = static_cast<std::uint32_t>(LinkRejectReason::SerialsExhausted);

    /// Written by the initiator. linkSerial is set for callback links only: the server created the link first.
    struct LinkRequestPayload final
    {
        std::uint32_t kind; // LinkKind
        std::uint32_t linkSerial;
        std::uint64_t reserved;
    };

    /// Written by the responder side. linkSerial is set for call links only: N created the link on request.
    struct LinkRequestOutcome final
    {
        std::uint32_t linkSerial;
        std::uint32_t rejectReason; // LinkRejectReason
        std::uint64_t reserved;
    };

    struct alignas(64) LinkRequestSlot final
    {
        std::atomic<std::uint32_t> state;       // 0: requestSlotWord
        std::uint32_t reserved0;                // 4
        LinkRequestPayload payload;             // 8
        LinkRequestOutcome outcome;             // 24
        std::array<std::uint64_t, 3> reserved1; // 40
    };
    static_assert(sizeof(LinkRequestSlot) == 64U, "one cache line per request slot");

    static_assert((sizeof(ReleaseEntry) == 32U) && (alignof(ReleaseEntry) == 32U), "release entries take 32 bytes");

    // ---------------------------------------------------------------------------------------------------------------
    // Link: <endpoint>.<nonce>.c<serial> (call link) or .b<serial> (callback link)

    enum class LinkState : std::uint32_t
    {
        Pending = 0U,
        Attached = 1U,
        Abandoned = 2U
    };

    struct LinkFields final
    {
        std::uint32_t kind; // LinkKind
        std::uint32_t linkSerial;
        std::uint32_t requestIndex;                 // request slot i is link index i
        std::uint32_t stackBytes;                   // ControlBlockFields::stackBytes
        std::uint32_t mailboxBytes;                 // ControlBlockFields::mailboxBytes
        std::uint32_t messageHeaderBytes;           // sizeof(MessageHeader)
        std::array<std::uint32_t, 2> mailboxOffset; // [0] toResponder, [1] toInitiator
        std::array<std::uint64_t, 3> reserved;
    };
    static_assert(sizeof(LinkFields) == 56U, "LinkFields is part of the shared layouts");

    struct alignas(64) LinkHeader final
    {
        ObjectHeader object;              // 0: object.fields.connectionId is set
        std::atomic<std::uint32_t> state; // 64: LinkState
        std::uint32_t reserved0;          // 68
        LinkFields fields;                // 72
    };
    static_assert(sizeof(LinkHeader) == 128U, "the first mailbox starts at 128");

    // Mailbox state word bits.
    constexpr std::uint32_t MailboxFull = 1U;
    constexpr std::uint32_t MailboxClosed = 2U;
    constexpr std::uint32_t MailboxStopping = 4U;
    constexpr std::uint32_t MailboxKnownBits = 7U;

    /// Used part of a stack region: [0, top) and [bottom, stackBytes).
    struct Extent final
    {
        std::uint32_t top;
        std::uint32_t bottom;
    };

    /// Pointer-copy entries of a message; at least one, so the array is never empty.
    constexpr std::size_t PointerCopySlots = (MaxCallbackPointerCopyCount > 0U) ? MaxCallbackPointerCopyCount : 1U;

    /// Header of a message in a mailbox. Receivers copy it before they validate it.
    struct MessageHeader final
    {
        std::uint32_t kind;             // MessageKind
        std::uint32_t depth;            // nesting level on this link; 1 for a top-level request
        std::uint64_t fingerprint;      // signature fingerprint; 0 when not checked
        std::uint64_t callbackObjectId; // CallbackCall
        std::uint32_t failureCode;      // Failure: FailureCode
        std::uint32_t flags;            // requests: MessageCopyBack
        std::uint32_t pointerCopyCount; // CallbackCall: at most MaxCallbackPointerCopyCount
        std::uint32_t reserved;
        Extent regionA; // requests: arguments; replies: returned arguments (with MessageCopyBack only)
        Extent regionB; // replies: return value
        std::array<char, MaxFunctionNameBytes> functionName;
        std::array<char, MaxCallbackTypeNameBytes> callbackTypeName;
        std::array<WirePointerCopy, PointerCopySlots> pointerCopies;
        std::array<char, ErrorTextBytes> errorText;
    };
    static_assert(std::is_trivially_copyable<MessageHeader>::value && std::is_standard_layout<MessageHeader>::value,
                  "messages are copied with memcpy");
    static_assert(alignof(MessageHeader) == 8U, "the message header has the alignment of its 64-bit fields");

    /// Bytes a message header takes in a mailbox.
    constexpr std::uint32_t MessageHeaderStride = static_cast<std::uint32_t>(roundUp64(sizeof(MessageHeader)));

    /// Offset of the message header in a mailbox; the state word line comes first.
    constexpr std::uint32_t MailboxMessageOffset = 64U;

    /// Offset of region A in a mailbox; region B follows it after stackBytes.
    constexpr std::uint32_t MailboxRegionsOffset = MailboxMessageOffset + MessageHeaderStride;

    /// Bytes of one mailbox of a link whose stacks have `stackBytes`: state line, message header, regions A and B.
    constexpr std::uint64_t mailboxBytesFor(const std::uint64_t stackBytes) noexcept
    {
        return std::uint64_t{MailboxRegionsOffset} + (2U * stackBytes);
    }

    /// Bytes of a link whose stacks have `stackBytes`: the header and two mailboxes.
    constexpr std::uint64_t linkBytesFor(const std::uint64_t stackBytes) noexcept
    {
        return std::uint64_t{sizeof(LinkHeader)} + (2U * mailboxBytesFor(stackBytes));
    }

    /// Wire values of this build.
    constexpr WireValues localWireValues() noexcept
    {
        return WireValues{static_cast<std::uint32_t>(MaxFunctionNameBytes),
                          static_cast<std::uint32_t>(MaxCallbackTypeNameBytes),
                          static_cast<std::uint32_t>(MaxCallbackPointerCopyCount),
                          static_cast<std::uint32_t>(MaxEndpointNameBytes),
                          ErrorTextBytes,
                          static_cast<std::uint32_t>(sizeof(MessageHeader))};
    }

    // Every plain struct that openers copy with memcpy.
    static_assert(std::is_trivially_copyable<ObjectFields>::value, "copied with memcpy");
    static_assert(std::is_trivially_copyable<ListenerFields>::value, "copied with memcpy");
    static_assert(std::is_trivially_copyable<ListenerRequest>::value, "copied with memcpy");
    static_assert(std::is_trivially_copyable<ListenerResult>::value, "copied with memcpy");
    static_assert(std::is_trivially_copyable<ControlBlockFields>::value, "copied with memcpy");
    static_assert(std::is_trivially_copyable<LinkRequestPayload>::value, "copied with memcpy");
    static_assert(std::is_trivially_copyable<LinkRequestOutcome>::value, "copied with memcpy");
    static_assert(std::is_trivially_copyable<LinkFields>::value, "copied with memcpy");
    static_assert(std::is_trivially_copyable<ProcessRecord>::value, "copied with memcpy");
    static_assert(std::is_trivially_copyable<ReleaseEntry>::value, "copied with memcpy");

    // Offsets inside the plain structs, so that every compiler lays them out alike. Structs that hold atomics are
    // checked by the tests instead: offsetof is not portable for them.
    static_assert((offsetof(ObjectFields, totalBytes) == 16U) && (offsetof(ObjectFields, nonce) == 24U) &&
                      (offsetof(ObjectFields, connectionId) == 32U) && (offsetof(ObjectFields, reserved1) == 40U),
                  "ObjectFields offsets");
    static_assert((offsetof(ListenerRequest, clientStackBound) == 24U) && (offsetof(ListenerResult, reserved) == 8U),
                  "listener request and result offsets");
    static_assert((offsetof(ListenerFields, owner) == 8U) && (offsetof(ListenerFields, reserved) == 32U),
                  "ListenerFields offsets");
    static_assert((offsetof(ControlBlockFields, stackBytes) == 24U) &&
                      (offsetof(ControlBlockFields, linkBytes) == 32U) &&
                      (offsetof(ControlBlockFields, maxLinksPerDirection) == 40U) &&
                      (offsetof(ControlBlockFields, requestsOffset) == 48U) &&
                      (offsetof(ControlBlockFields, releaseOffset) == 56U) &&
                      (offsetof(ControlBlockFields, server) == 64U) && (offsetof(ControlBlockFields, reserved1) == 88U),
                  "ControlBlockFields offsets");
    static_assert((offsetof(LinkFields, mailboxOffset) == 24U) && (offsetof(LinkFields, reserved) == 32U),
                  "LinkFields offsets");
    static_assert((offsetof(MessageHeader, fingerprint) == 8U) && (offsetof(MessageHeader, failureCode) == 24U) &&
                      (offsetof(MessageHeader, regionA) == 40U) && (offsetof(MessageHeader, functionName) == 56U),
                  "MessageHeader offsets");

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
