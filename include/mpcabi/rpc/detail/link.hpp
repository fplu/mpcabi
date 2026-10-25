// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Links: the shared object that pairs one initiator thread with one responder thread through two single-slot
/// mailboxes, the message protocol on those mailboxes, and the responder loop.

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/control_block.hpp>
#include <mpcabi/rpc/detail/names.hpp>
#include <mpcabi/rpc/detail/shared_layout.hpp>
#include <mpcabi/rpc/detail/stack.hpp>
#include <mpcabi/rpc/detail/thread_state.hpp>
#include <mpcabi/thread/wait_word.hpp>
#include <string>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// A message to send on a link: the header fields, the names as terminated strings, and the stacks whose used
    /// extents travel as regions A and B. A null string or stack sends an empty one. Stacks have the link's stack
    /// size; the names and pointer copies fit their wire fields (call() checks requests before routing them).
    struct OutgoingMessage final
    {
        MessageKind kind;
        std::uint32_t depth;
        std::uint64_t fingerprint;
        std::uint64_t callbackObjectId;
        FailureCode failureCode;
        std::uint32_t flags;
        const char* functionName;
        const char* callbackTypeName;
        const WirePointerCopy* pointerCopies;
        std::uint32_t pointerCopyCount;

        /// Failure replies; cut at ErrorTextBytes - 1 bytes.
        const char* errorText;

        const SharedStack* regionA;
        const SharedStack* regionB;
    };

    enum class SendResult : std::uint8_t
    {
        /// The message is in the mailbox and its receiver was woken.
        Sent,

        /// The mailbox was closed before the message was published: the receiver gets nothing.
        NotDelivered
    };

    enum class ReceiveResult : std::uint8_t
    {
        /// A message waits in the mailbox. Its header passed validation; the regions stay in the mailbox until
        /// consume().
        Message,

        /// The mailbox is closed and holds no message.
        Closed,

        /// The mailbox holds no message, STOPPING is set, and the receiver stops on it.
        Stopping,

        /// The deadline passed with nothing to receive.
        TimedOut
    };

    /// One link of a connection: "<endpoint>.<nonce>.c<serial>" for a call link, ".b<serial>" for a callback link. The
    /// initiator end sends requests on mailbox 0 (toResponder) and receives replies and nested requests on mailbox 1
    /// (toInitiator); the responder end the other way round. Messages alternate strictly, so each mailbox holds at most
    /// one message, and exactly one thread ever sleeps on each mailbox word: the responder thread on mailbox 0, the
    /// initiator thread on mailbox 1 (WakeMode::SingleSleeper).
    ///
    /// The connection's link table owns a link; dispatch entries, calls and responder threads pin it with shared
    /// pointers, and registry entries refer to it weakly. Thread-safe: any thread may close it, the two end threads
    /// send and receive.
    class Link final
    {
      public:
        /// Creator side (N for call links, E for callback links): creates the link of request slot `requestIndex` with
        /// serial `linkSerial` for the connection of `block`, preallocated and without a kept descriptor, initializes
        /// its header and both mailboxes, constructs the Creator handles of the mailbox words, calls
        /// TestHooks::linkCreated, then publishes magic. Each violation() on the link counts in `violations`, which
        /// outlives the link. Throws RpcError OsError when the object or a word cannot be created.
        static std::shared_ptr<Link> create(const ControlBlock& block, LinkKind kind, std::uint32_t linkSerial,
                                            std::uint32_t requestIndex, const mpcabi::os::ObjectAccess& access,
                                            std::atomic<std::uint64_t>* violations);

        /// Opener side (T for call links, D_E for callback links): opens the link that the creator announced and
        /// validates a copy of its header against `block` and the expected kind, serial and slot. Throws TransportError
        /// ProtocolMismatch when a field differs, TransportError Timeout when the creator abandoned the link, and
        /// RpcError OsError when the object or a word cannot be opened.
        static std::shared_ptr<Link> open(const ControlBlock& block, LinkKind kind, std::uint32_t linkSerial,
                                          std::uint32_t requestIndex, const mpcabi::os::ObjectAccess& access);

        /// Unmaps the link. Never joins or waits.
        ~Link() noexcept;

        Link(const Link&) = delete;
        Link& operator=(const Link&) = delete;
        Link(Link&&) = delete;
        Link& operator=(Link&&) = delete;

        LinkKind kind() const noexcept;
        std::uint32_t serial() const noexcept;
        std::uint32_t requestIndex() const noexcept;

        /// Stack size of both regions of each mailbox.
        MPCABI_API std::size_t stackBytes() const noexcept;

        MPCABI_API const ObjectName& name() const noexcept;
        mpcabi::os::SharedMemory& memory() noexcept;

        /// currentForkGeneration() when this process created or opened the link.
        std::uint64_t forkGeneration() const noexcept;

        /// Opener: moves the link from Pending to Attached, then removes its name (Linux), which nobody opens any
        /// more. Throws TransportError Timeout when the creator abandoned it first, ProtocolMismatch for an unknown
        /// state.
        void attach();

        /// Creator: gives up a link that was never attached: Pending becomes Abandoned and both mailboxes close.
        /// Returns false when the opener attached first; the creator then serves the link whatever its deadline.
        bool abandon() noexcept;

        /// Closes both mailboxes and wakes their sleepers: every later send fails and every receive returns Closed
        /// once the mailbox is empty. Idempotent; never allocates or locks, so the thread-exit hook may call it.
        /// Does nothing in a fork child.
        void closeLocal() noexcept;

        /// Server stop: sets STOPPING on mailbox 0 and wakes the responder, which leaves once idle.
        void stop() noexcept;

        /// Whether either mailbox is closed.
        MPCABI_API bool closed() const noexcept;

        /// Sends `message` from the `from` end: writes the header and the used extents, then sets FULL and wakes the
        /// receiver. Returns NotDelivered when the mailbox was closed before FULL was set. Throws, after closing the
        /// link, TransportError ProtocolMismatch when the mailbox still holds a message, and RpcError OsError when the
        /// wake fails. TransportError Closed in a fork child.
        MPCABI_API SendResult send(LinkSide from, const OutgoingMessage& message);

        /// Waits at the `at` end until a message arrives, the mailbox closes, `deadline` passes (time_point::max():
        /// never), or, with `stopOnStopping`, STOPPING is set while the mailbox is empty. A message is copied into
        /// `snapshot`, its strings terminated and validated before it is reported; `observed` gets the mailbox word
        /// that held it. A message wins over CLOSED. Throws, after closing the link, TransportError ProtocolMismatch
        /// for an invalid header or word and RpcError OsError when the wait fails. TransportError Closed in a fork
        /// child.
        MPCABI_API ReceiveResult receive(LinkSide at, MessageHeader& snapshot, std::uint32_t& observed,
                                         std::chrono::steady_clock::time_point deadline, bool stopOnStopping);

        /// Copies region A (`regionB` false) or B of the message waiting at the `at` end into `into`, which has the
        /// link's stack size, using the validated `extent` of the snapshot. Throws RpcError InvalidArgument for a
        /// stack of another size.
        MPCABI_API void readRegion(LinkSide at, const Extent& extent, bool regionB, SharedStack& into) const;

        /// Clears FULL at the `at` end once the message was copied out: the sender may use the mailbox again.
        MPCABI_API void consume(LinkSide at) noexcept;

        /// Closes the link for a protocol violation of the peer, then throws TransportError ProtocolMismatch naming
        /// the link and `problem`.
        [[noreturn]] void violation(const std::string& problem);

      private:
        friend struct LinkTestAccess;

        Link(mpcabi::os::SharedMemory&& memory, const ObjectName& name, LinkKind kind, std::uint32_t linkSerial,
             std::uint32_t requestIndex, std::uint32_t stackBytes, std::uint32_t mailboxBytes,
             thread::SharedWaitWordRef&& toResponder, thread::SharedWaitWordRef&& toInitiator,
             std::atomic<std::uint64_t>* violations) noexcept;

        LinkHeader& header() noexcept;
        unsigned char* mailbox(std::uint32_t index) noexcept;
        const unsigned char* mailbox(std::uint32_t index) const noexcept;
        MessageHeader& message(std::uint32_t index) noexcept;
        thread::SharedWaitWordRef& word(std::uint32_t index) noexcept;

        /// The state word of mailbox `index`.
        std::uint32_t mailboxState(std::uint32_t index) const noexcept;

        bool inForkChild() const noexcept;

        /// Calls violation() for the first field of the message copy `header` that is invalid. The names are terminated
        /// already; the depth is checked by the caller, which knows what it waits for. A valid header costs no
        /// allocation.
        void checkMessage(const MessageHeader& header);

        // The mapping is declared first, so the word handles go before it.
        mpcabi::os::SharedMemory memory_;
        ObjectName name_;
        LinkKind kind_;
        std::uint32_t serial_;
        std::uint32_t requestIndex_;
        std::uint32_t stackBytes_;
        std::uint32_t mailboxBytes_;
        std::uint64_t forkGeneration_;
        thread::SharedWaitWordRef toResponder_;
        thread::SharedWaitWordRef toInitiator_;

        /// ServerStats::brokenLinks of the server that created the link; null on the opener side.
        std::atomic<std::uint64_t>* violations_;
    };

    /// The responder loop of a link on its responder thread: S_T for a call link, D_E for a callback link. Serves
    /// top-level requests until the link closes, the initiator breaks the protocol, or STOPPING finds it idle. Waits
    /// for the first message until `firstMessageDeadline`, then abandons a link nobody attached; D_E attached the link
    /// itself and passes time_point::max(). Closes the link on every exit; the caller then marks the thread finished
    /// and rings its watcher.
    MPCABI_API void serveLink(Connection& connection, const std::shared_ptr<Link>& link,
                              std::chrono::steady_clock::time_point firstMessageDeadline) noexcept;

    /// Views of links for tests.
    struct MPCABI_API LinkTestAccess final
    {
        /// The calling thread's own link of `connection`, or null.
        static std::shared_ptr<Link> threadLink(const Connection& connection) noexcept;

        /// Closes `link` as a failing end would.
        static void close(Link& link) noexcept;

        /// The state word of mailbox `index`: 0 toResponder, 1 toInitiator.
        static std::uint32_t mailboxState(const Link& link, std::uint32_t index) noexcept;

        /// Sets `bits` in the state word of mailbox `index` and wakes its receiver, as a broken peer would.
        static void setMailboxBits(Link& link, std::uint32_t index, std::uint32_t bits) noexcept;

        /// The message header in mailbox `index`, for a test that rewrites it under its receiver.
        static MessageHeader& message(Link& link, std::uint32_t index) noexcept;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
