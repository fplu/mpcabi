// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/link.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/test_hooks.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <new>
#include <string>
#include <utility>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        using mpcabi::detail::LastErrorCode;
        using Clock = std::chrono::steady_clock;

        /// Mailbox indexes; each is also the role of its word.
        constexpr std::uint32_t ToResponder = 0U;
        constexpr std::uint32_t ToInitiator = 1U;

        constexpr auto LinkHeaderBytes = static_cast<std::uint32_t>(sizeof(LinkHeader));
        constexpr auto MessageHeaderBytes = static_cast<std::uint32_t>(sizeof(MessageHeader));

        constexpr auto StatePending = static_cast<std::uint32_t>(LinkState::Pending);
        constexpr auto StateAttached = static_cast<std::uint32_t>(LinkState::Attached);
        constexpr auto StateAbandoned = static_cast<std::uint32_t>(LinkState::Abandoned);

        /// Highest FailureCode value.
        constexpr auto MaxFailureCode = static_cast<std::uint32_t>(FailureCode::Released);

        std::string text(const std::uint64_t value)
        {
            return std::to_string(value);
        }

        /// The mailbox that the `side` end receives on.
        std::uint32_t incoming(const LinkSide side) noexcept
        {
            return (side == LinkSide::Initiator) ? ToInitiator : ToResponder;
        }

        /// The mailbox that the `side` end sends on.
        std::uint32_t outgoing(const LinkSide side) noexcept
        {
            return (side == LinkSide::Initiator) ? ToResponder : ToInitiator;
        }

        bool isRequest(const std::uint32_t kind) noexcept
        {
            return (kind == static_cast<std::uint32_t>(MessageKind::FunctionCall)) ||
                   (kind == static_cast<std::uint32_t>(MessageKind::CallbackCall));
        }

        [[noreturn]] void failMismatch(const std::string& message)
        {
            fail<TransportError>(LastErrorCode::ProtocolMismatch, message);
        }

        /// The state line of mailbox `index` of a link mapped at `base`.
        WordLine& mailboxLine(unsigned char* const base, const std::uint32_t mailboxBytes,
                              const std::uint32_t index) noexcept
        {
            return *reinterpret_cast<WordLine*>(base + LinkHeaderBytes + (std::size_t{index} * mailboxBytes));
        }

        thread::SharedWaitWordRef wordRef(thread::SharedWaitWord& word, const ObjectName& name,
                                          const std::uint32_t role, const thread::WaitWordSide side,
                                          const mpcabi::os::ObjectAccess& access)
        {
            return thread::SharedWaitWordRef{word, name.c_str(), role, side, thread::WakeMode::SingleSleeper, access};
        }

        /// Writes every field and word of a fresh, zero-filled link except magic.
        void initializeLink(mpcabi::os::SharedMemory& memory, const ControlBlock& block, const LinkKind kind,
                            const std::uint32_t linkSerial, const std::uint32_t requestIndex) noexcept
        {
            const ControlBlockLayout& layout = block.layout();
            auto& header = *static_cast<LinkHeader*>(memory.data());
            const ObjectFields object{static_cast<std::uint32_t>(ObjectKind::Link),
                                      ProtocolVersion,
                                      TransportAbiMarker,
                                      LinkHeaderBytes,
                                      layout.linkBytes,
                                      block.nonce(),
                                      block.connectionId(),
                                      0U,
                                      0U};
            std::memcpy(&header.object.fields, &object, sizeof(object));
            const LinkFields fields{
                static_cast<std::uint32_t>(kind),
                linkSerial,
                requestIndex,
                layout.stackBytes,
                layout.mailboxBytes,
                MessageHeaderBytes,
                std::array<std::uint32_t, 2U>{{LinkHeaderBytes, LinkHeaderBytes + layout.mailboxBytes}},
                {}};
            std::memcpy(&header.fields, &fields, sizeof(fields));
            // Nobody can reach a word before magic is published, so constructing the atomics in place is safe.
            new (&header.state) std::atomic<std::uint32_t>{StatePending};
            auto* const base = static_cast<unsigned char*>(memory.data());
            for (const std::uint32_t index : {ToResponder, ToInitiator})
            {
                thread::initializeSharedWaitWord(mailboxLine(base, layout.mailboxBytes, index).word, 0U);
            }
        }

        /// Throws ProtocolMismatch naming `field` unless the stored value is the expected one.
        void checkField(const std::string& where, const char* const field, const std::uint64_t stored,
                        const std::uint64_t expected)
        {
            if (stored != expected)
            {
                failMismatch(where + ": " + field + " is " + text(stored) + ", expected " + text(expected));
            }
        }

        /// Validates the copies of a link's fields against its connection and the request that announced it (plan
        /// 6.3).
        void validateLinkFields(const std::string& where, const ObjectFields& object, const LinkFields& fields,
                                const ControlBlock& block, const LinkKind kind, const std::uint32_t linkSerial,
                                const std::uint32_t requestIndex, const std::size_t mappedBytes)
        {
            const ControlBlockLayout& layout = block.layout();
            if (object.kind != static_cast<std::uint32_t>(ObjectKind::Link))
            {
                failMismatch(where + " has object kind " + text(object.kind) + ", not a link");
            }
            if (object.protocolVersion != ProtocolVersion)
            {
                failMismatch(where + " has protocol version " + text(object.protocolVersion) + ", this process " +
                             text(ProtocolVersion));
            }
            if (object.abiMarker != TransportAbiMarker)
            {
                failMismatch(where + " comes from another data model (ABI marker " + text(object.abiMarker) +
                             ", this process " + text(TransportAbiMarker) + ")");
            }
            checkField(where, "headerBytes", object.headerBytes, LinkHeaderBytes);
            checkField(where, "nonce", object.nonce, block.nonce());
            checkField(where, "connectionId", object.connectionId, block.connectionId());
            checkField(where, "kind", fields.kind, static_cast<std::uint32_t>(kind));
            checkField(where, "linkSerial", fields.linkSerial, linkSerial);
            checkField(where, "requestIndex", fields.requestIndex, requestIndex);
            checkField(where, "stackBytes", fields.stackBytes, layout.stackBytes);
            checkField(where, "mailboxBytes", fields.mailboxBytes, layout.mailboxBytes);
            checkField(where, "messageHeaderBytes", fields.messageHeaderBytes, MessageHeaderBytes);
            checkField(where, "mailboxOffset[0]", fields.mailboxOffset[0], LinkHeaderBytes);
            checkField(where, "mailboxOffset[1]", fields.mailboxOffset[1],
                       std::uint64_t{LinkHeaderBytes} + layout.mailboxBytes);
            checkField(where, "totalBytes", object.totalBytes, layout.linkBytes);
            if (object.totalBytes > mappedBytes)
            {
                failMismatch(where + " has " + text(object.totalBytes) + " bytes, more than the " + text(mappedBytes) +
                             " bytes mapped");
            }
        }

        bool extentFits(const Extent& extent, const std::uint32_t stackBytes) noexcept
        {
            return (extent.top <= extent.bottom) && (extent.bottom <= stackBytes);
        }

        std::string extentText(const Extent& extent)
        {
            return "[" + text(extent.top) + ", " + text(extent.bottom) + "]";
        }

        /// Copies the terminated `name` into `field`; null copies an empty name. Returns false when it does not fit.
        template <std::size_t TBytes>
        bool copyName(std::array<char, TBytes>& field, const char* const name) noexcept
        {
            if (name == nullptr)
            {
                field[0] = '\0';
                return true;
            }
            for (std::size_t index = 0U; index < TBytes; ++index)
            {
                field[index] = name[index];
                if (name[index] == '\0')
                {
                    return true;
                }
            }
            return false;
        }

        /// Copies `message`, cut to fit, and a terminator into `field`; null copies an empty text.
        template <std::size_t TBytes>
        void copyText(std::array<char, TBytes>& field, const char* const message) noexcept
        {
            std::size_t index = 0U;
            if (message != nullptr)
            {
                while (((index + 1U) < TBytes) && (message[index] != '\0'))
                {
                    field[index] = message[index];
                    ++index;
                }
            }
            field[index] = '\0';
        }

        /// Writes the used extents of `stack`, or nothing for a null stack, into `region` and returns their extent.
        Extent writeRegion(unsigned char* const region, const SharedStack* const stack,
                           const std::uint32_t stackBytes) noexcept
        {
            if (stack == nullptr)
            {
                return Extent{0U, stackBytes};
            }
            const auto top = static_cast<std::uint32_t>(stack->topBytes());
            const auto bottom = static_cast<std::uint32_t>(stack->bottomOffset());
            if (top != 0U)
            {
                std::memcpy(region, stack->data(), top);
            }
            if (bottom < stackBytes)
            {
                std::memcpy(region + bottom, stack->data() + bottom, stackBytes - bottom);
            }
            return Extent{top, bottom};
        }

        bool sizedFor(const SharedStack* const stack, const std::uint32_t stackBytes) noexcept
        {
            return (stack == nullptr) || (stack->capacity() == stackBytes);
        }
    } // namespace

    Link::Link(mpcabi::os::SharedMemory&& memory, const ObjectName& name, const LinkKind kind,
               const std::uint32_t linkSerial, const std::uint32_t requestIndex, const std::uint32_t stackBytes,
               const std::uint32_t mailboxBytes, thread::SharedWaitWordRef&& toResponder,
               thread::SharedWaitWordRef&& toInitiator, std::atomic<std::uint64_t>* const violations) noexcept
        : memory_{std::move(memory)}, name_{name}, kind_{kind}, serial_{linkSerial}, requestIndex_{requestIndex},
          stackBytes_{stackBytes}, mailboxBytes_{mailboxBytes}, forkGeneration_{currentForkGeneration()},
          toResponder_{std::move(toResponder)}, toInitiator_{std::move(toInitiator)}, violations_{violations}
    {
    }

    Link::~Link() noexcept = default;

    std::shared_ptr<Link> Link::create(const ControlBlock& block, const LinkKind kind, const std::uint32_t linkSerial,
                                       const std::uint32_t requestIndex, const mpcabi::os::ObjectAccess& access,
                                       std::atomic<std::uint64_t>* const violations)
    {
        const ObjectName name = linkName(block.endpoint().c_str(), block.nonce(), kind, linkSerial);
        const ControlBlockLayout& layout = block.layout();
        try
        {
            mpcabi::os::SharedMemoryOptions options{};
            options.access = access;
            options.preallocate = true;
            options.keepDescriptor = false;
            mpcabi::os::SharedMemory memory =
                mpcabi::os::SharedMemory::createNew(name.c_str(), static_cast<std::size_t>(layout.linkBytes), options);
            initializeLink(memory, block, kind, linkSerial, requestIndex);
            auto* const base = static_cast<unsigned char*>(memory.data());
            const thread::WaitWordSide creator = thread::WaitWordSide::Creator;
            thread::SharedWaitWordRef toResponder =
                wordRef(mailboxLine(base, layout.mailboxBytes, ToResponder).word, name, ToResponder, creator, access);
            thread::SharedWaitWordRef toInitiator =
                wordRef(mailboxLine(base, layout.mailboxBytes, ToInitiator).word, name, ToInitiator, creator, access);
            const TestHooks::LinkCreated hook = TestHooks::linkCreated.load(std::memory_order_acquire);
            if (hook != nullptr)
            {
                hook(memory);
            }
            static_cast<LinkHeader*>(memory.data())->object.magic.store(ObjectMagic, std::memory_order_release);
            return std::shared_ptr<Link>{new Link{std::move(memory), name, kind, linkSerial, requestIndex,
                                                  layout.stackBytes, layout.mailboxBytes, std::move(toResponder),
                                                  std::move(toInitiator), violations}};
        }
        catch (const mpcabi::os::Error& error)
        {
            fail<RpcError>(LastErrorCode::OsError,
                           std::string{"cannot create link "} + name.c_str() + ": " + error.what());
        }
    }

    std::shared_ptr<Link> Link::open(const ControlBlock& block, const LinkKind kind, const std::uint32_t linkSerial,
                                     const std::uint32_t requestIndex, const mpcabi::os::ObjectAccess& access)
    {
        const ObjectName name = linkName(block.endpoint().c_str(), block.nonce(), kind, linkSerial);
        const ControlBlockLayout& layout = block.layout();
        mpcabi::os::SharedMemory memory{};
        try
        {
            mpcabi::os::SharedMemoryOptions options{};
            options.access = access;
            options.preallocate = false;
            options.keepDescriptor = false;
            memory = mpcabi::os::SharedMemory::openExisting(name.c_str(), sizeof(LinkHeader), options);
        }
        catch (const mpcabi::os::Error& error)
        {
            fail<RpcError>(LastErrorCode::OsError,
                           std::string{"cannot open link "} + name.c_str() + ": " + error.what());
        }

        auto& header = *static_cast<LinkHeader*>(memory.data());
        const std::string where = std::string{"link "} + name.c_str();
        if (header.object.magic.load(std::memory_order_acquire) != ObjectMagic)
        {
            failMismatch(where + " is not published");
        }
        ObjectFields object{};
        std::memcpy(&object, &header.object.fields, sizeof(object));
        LinkFields fields{};
        std::memcpy(&fields, &header.fields, sizeof(fields));
        validateLinkFields(where, object, fields, block, kind, linkSerial, requestIndex, memory.size());
        const std::uint32_t state = header.state.load(std::memory_order_acquire);
        if (state == StateAbandoned)
        {
            fail<TransportError>(LastErrorCode::Timeout,
                                 "the creator of " + where + " abandoned it before this thread attached it");
        }
        if (state != StatePending)
        {
            failMismatch(where + " is in state " + text(state) + ", not Pending");
        }
        try
        {
            auto* const base = static_cast<unsigned char*>(memory.data());
            const thread::WaitWordSide opener = thread::WaitWordSide::Opener;
            thread::SharedWaitWordRef toResponder =
                wordRef(mailboxLine(base, layout.mailboxBytes, ToResponder).word, name, ToResponder, opener, access);
            thread::SharedWaitWordRef toInitiator =
                wordRef(mailboxLine(base, layout.mailboxBytes, ToInitiator).word, name, ToInitiator, opener, access);
            return std::shared_ptr<Link>{new Link{std::move(memory), name, kind, linkSerial, requestIndex,
                                                  layout.stackBytes, layout.mailboxBytes, std::move(toResponder),
                                                  std::move(toInitiator), nullptr}};
        }
        catch (const mpcabi::os::Error& error)
        {
            fail<RpcError>(LastErrorCode::OsError,
                           "cannot open the wait words of " + where + ": " + std::string{error.what()});
        }
    }

    LinkKind Link::kind() const noexcept
    {
        return kind_;
    }

    std::uint32_t Link::serial() const noexcept
    {
        return serial_;
    }

    std::uint32_t Link::requestIndex() const noexcept
    {
        return requestIndex_;
    }

    std::size_t Link::stackBytes() const noexcept
    {
        return stackBytes_;
    }

    const ObjectName& Link::name() const noexcept
    {
        return name_;
    }

    mpcabi::os::SharedMemory& Link::memory() noexcept
    {
        return memory_;
    }

    std::uint64_t Link::forkGeneration() const noexcept
    {
        return forkGeneration_;
    }

    void Link::attach()
    {
        if (inForkChild())
        {
            fail<TransportError>(LastErrorCode::Closed, std::string{"link "} + name_.c_str() +
                                                            " was opened before fork; it is not usable here");
        }
        std::uint32_t expected = StatePending;
        if (header().state.compare_exchange_strong(expected, StateAttached, std::memory_order_acq_rel))
        {
            // Nobody opens the link any more.
            memory_.unlinkName();
            return;
        }
        if (expected == StateAbandoned)
        {
            fail<TransportError>(LastErrorCode::Timeout, std::string{"the creator of link "} + name_.c_str() +
                                                             " abandoned it before this thread attached it");
        }
        violation("the link state " + text(expected) + " is not Pending");
    }

    bool Link::abandon() noexcept
    {
        if (inForkChild())
        {
            return true;
        }
        std::uint32_t expected = StatePending;
        if ((!header().state.compare_exchange_strong(expected, StateAbandoned, std::memory_order_acq_rel)) &&
            (expected == StateAttached))
        {
            return false;
        }
        // Abandoned now, or a state nobody can serve.
        closeLocal();
        return true;
    }

    void Link::closeLocal() noexcept
    {
        if (inForkChild())
        {
            return;
        }
        toResponder_.value().fetch_or(MailboxClosed, std::memory_order_acq_rel);
        toInitiator_.value().fetch_or(MailboxClosed, std::memory_order_acq_rel);
        // A failed wake breaks only that handle; the closed word stops every later wait anyway.
        static_cast<void>(toResponder_.wakeAll());
        static_cast<void>(toInitiator_.wakeAll());
    }

    void Link::stop() noexcept
    {
        if (inForkChild())
        {
            return;
        }
        toResponder_.value().fetch_or(MailboxStopping, std::memory_order_acq_rel);
        static_cast<void>(toResponder_.wakeAll());
    }

    bool Link::closed() const noexcept
    {
        return ((mailboxState(ToResponder) | mailboxState(ToInitiator)) & MailboxClosed) != 0U;
    }

    SendResult Link::send(const LinkSide from, const OutgoingMessage& outgoingMessage)
    {
        if (inForkChild())
        {
            fail<TransportError>(LastErrorCode::Closed, std::string{"link "} + name_.c_str() +
                                                            " was opened before fork; it is not usable here");
        }
        const std::uint32_t index = outgoing(from);
        thread::SharedWaitWordRef& state = word(index);
        std::uint32_t observed = state.value().load(std::memory_order_acquire);
        if ((observed & MailboxClosed) != 0U)
        {
            return SendResult::NotDelivered;
        }
        if ((observed & (MailboxFull | ~MailboxKnownBits)) != 0U)
        {
            violation("mailbox " + text(index) + " holds the state " + text(observed) + " when a message is sent");
        }
        if ((!sizedFor(outgoingMessage.regionA, stackBytes_)) || (!sizedFor(outgoingMessage.regionB, stackBytes_)))
        {
            fail<RpcError>(LastErrorCode::InvalidArgument, "a stack sent on link " + std::string{name_.c_str()} +
                                                               " does not hold the link's " + text(stackBytes_) +
                                                               " bytes");
        }

        // The receiver reads nothing before FULL is set, so plain writes suffice.
        MessageHeader& header = message(index);
        header.kind = static_cast<std::uint32_t>(outgoingMessage.kind);
        header.depth = outgoingMessage.depth;
        header.fingerprint = outgoingMessage.fingerprint;
        header.callbackObjectId = outgoingMessage.callbackObjectId;
        header.failureCode = static_cast<std::uint32_t>(outgoingMessage.failureCode);
        header.flags = outgoingMessage.flags;
        header.reserved = 0U;
        if ((!copyName(header.functionName, outgoingMessage.functionName)) ||
            (!copyName(header.callbackTypeName, outgoingMessage.callbackTypeName)) ||
            (outgoingMessage.pointerCopyCount > MaxCallbackPointerCopyCount) ||
            ((outgoingMessage.pointerCopyCount != 0U) && (outgoingMessage.pointerCopies == nullptr)))
        {
            fail<RpcError>(LastErrorCode::InvalidArgument,
                           "a message for link " + std::string{name_.c_str()} + " does not fit its wire fields");
        }
        header.pointerCopyCount = outgoingMessage.pointerCopyCount;
        if (outgoingMessage.pointerCopyCount != 0U)
        {
            std::memcpy(header.pointerCopies.data(), outgoingMessage.pointerCopies,
                        std::size_t{outgoingMessage.pointerCopyCount} * sizeof(WirePointerCopy));
        }
        copyText(header.errorText, outgoingMessage.errorText);
        unsigned char* const regions = mailbox(index) + MailboxRegionsOffset;
        header.regionA = writeRegion(regions, outgoingMessage.regionA, stackBytes_);
        header.regionB = writeRegion(regions + stackBytes_, outgoingMessage.regionB, stackBytes_);
        const TestHooks::MessageWritten hook = TestHooks::messageWritten.load(std::memory_order_acquire);
        if (hook != nullptr)
        {
            hook(header);
        }

        while (!state.value().compare_exchange_weak(observed, observed | MailboxFull, std::memory_order_acq_rel,
                                                    std::memory_order_acquire))
        {
            if ((observed & MailboxClosed) != 0U)
            {
                return SendResult::NotDelivered;
            }
            if ((observed & (MailboxFull | ~MailboxKnownBits)) != 0U)
            {
                violation("mailbox " + text(index) + " changed to the state " + text(observed) +
                          " while a message was sent");
            }
            // Only STOPPING changed, or the exchange failed spuriously: publish again.
        }
        if (!state.wakeOne())
        {
            closeLocal();
            fail<RpcError>(LastErrorCode::OsError, "waking the receiver on link " + std::string{name_.c_str()} +
                                                       " failed; the link is closed and the message may be lost");
        }
        return SendResult::Sent;
    }

    ReceiveResult Link::receive(const LinkSide at, MessageHeader& snapshot, std::uint32_t& observed,
                                const std::chrono::steady_clock::time_point deadline, const bool stopOnStopping)
    {
        if (inForkChild())
        {
            fail<TransportError>(LastErrorCode::Closed, std::string{"link "} + name_.c_str() +
                                                            " was opened before fork; it is not usable here");
        }
        const std::uint32_t index = incoming(at);
        thread::SharedWaitWordRef& state = word(index);
        const bool timed = deadline != Clock::time_point::max();
        for (;;)
        {
            observed = state.value().load(std::memory_order_acquire);
            if ((observed & ~MailboxKnownBits) != 0U)
            {
                violation("mailbox " + text(index) + " holds the unknown state " + text(observed));
            }
            if ((observed & MailboxFull) != 0U)
            {
                // Snapshot first, then validate the copy only: the peer may change the mailbox meanwhile.
                std::memcpy(&snapshot, &message(index), sizeof(MessageHeader));
                snapshot.functionName.back() = '\0';
                snapshot.callbackTypeName.back() = '\0';
                snapshot.errorText.back() = '\0';
                checkMessage(snapshot);
                return ReceiveResult::Message;
            }
            if ((observed & MailboxClosed) != 0U)
            {
                return ReceiveResult::Closed;
            }
            if (stopOnStopping && ((observed & MailboxStopping) != 0U))
            {
                return ReceiveResult::Stopping;
            }
            if (timed && (Clock::now() >= deadline))
            {
                return ReceiveResult::TimedOut;
            }
            const thread::WaitResult result = timed ? state.wait(observed, deadline) : state.wait(observed);
            if (result == thread::WaitResult::Failed)
            {
                closeLocal();
                fail<RpcError>(LastErrorCode::OsError,
                               "waiting on link " + std::string{name_.c_str()} + " failed; the link is closed");
            }
        }
    }

    void Link::readRegion(const LinkSide at, const Extent& extent, const bool regionB, SharedStack& into) const
    {
        if (into.capacity() != stackBytes_)
        {
            fail<RpcError>(LastErrorCode::InvalidArgument, "a stack received on link " + std::string{name_.c_str()} +
                                                               " does not hold the link's " + text(stackBytes_) +
                                                               " bytes");
        }
        const unsigned char* const source =
            mailbox(incoming(at)) + MailboxRegionsOffset + (regionB ? std::size_t{stackBytes_} : std::size_t{0U});
        if (extent.top != 0U)
        {
            std::memcpy(into.data(), source, extent.top);
        }
        if (extent.bottom < stackBytes_)
        {
            std::memcpy(into.data() + extent.bottom, source + extent.bottom, stackBytes_ - extent.bottom);
        }
        into.setExtents(extent.top, extent.bottom);
    }

    void Link::consume(const LinkSide at) noexcept
    {
        if (inForkChild())
        {
            return;
        }
        word(incoming(at)).value().fetch_and(~MailboxFull, std::memory_order_release);
    }

    LinkHeader& Link::header() noexcept
    {
        return *static_cast<LinkHeader*>(memory_.data());
    }

    unsigned char* Link::mailbox(const std::uint32_t index) noexcept
    {
        return static_cast<unsigned char*>(memory_.data()) + LinkHeaderBytes + (std::size_t{index} * mailboxBytes_);
    }

    const unsigned char* Link::mailbox(const std::uint32_t index) const noexcept
    {
        return static_cast<const unsigned char*>(memory_.data()) + LinkHeaderBytes +
               (std::size_t{index} * mailboxBytes_);
    }

    MessageHeader& Link::message(const std::uint32_t index) noexcept
    {
        return *reinterpret_cast<MessageHeader*>(mailbox(index) + MailboxMessageOffset);
    }

    thread::SharedWaitWordRef& Link::word(const std::uint32_t index) noexcept
    {
        return (index == ToResponder) ? toResponder_ : toInitiator_;
    }

    std::uint32_t Link::mailboxState(const std::uint32_t index) const noexcept
    {
        return reinterpret_cast<const WordLine*>(mailbox(index))->word.value.load(std::memory_order_acquire);
    }

    bool Link::inForkChild() const noexcept
    {
        return forkGeneration_ != currentForkGeneration();
    }

    void Link::violation(const std::string& problem)
    {
        if (violations_ != nullptr)
        {
            violations_->fetch_add(1U, std::memory_order_relaxed);
        }
        closeLocal();
        failMismatch(std::string{"link "} + name_.c_str() + ": " + problem);
    }

    void Link::checkMessage(const MessageHeader& header)
    {
        if ((header.kind < static_cast<std::uint32_t>(MessageKind::FunctionCall)) ||
            (header.kind > static_cast<std::uint32_t>(MessageKind::Failure)))
        {
            violation("message kind " + text(header.kind) + " is unknown");
        }
        if (header.depth == 0U)
        {
            violation("message depth 0 is invalid");
        }
        if ((header.flags & ~MessageKnownFlags) != 0U)
        {
            violation("message flags " + text(header.flags) + " hold unknown bits");
        }
        if ((header.kind == static_cast<std::uint32_t>(MessageKind::Failure)) &&
            ((header.failureCode == 0U) || (header.failureCode > MaxFailureCode)))
        {
            violation("failure code " + text(header.failureCode) + " is unknown");
        }
        if (!extentFits(header.regionA, stackBytes_))
        {
            violation("region A " + extentText(header.regionA) + " does not fit a stack of " + text(stackBytes_) +
                      " bytes");
        }
        if (!extentFits(header.regionB, stackBytes_))
        {
            violation("region B " + extentText(header.regionB) + " does not fit a stack of " + text(stackBytes_) +
                      " bytes");
        }
        if (isRequest(header.kind) && ((header.regionB.top != 0U) || (header.regionB.bottom != stackBytes_)))
        {
            violation("a request carries the region B " + extentText(header.regionB));
        }
        if (header.pointerCopyCount > MaxCallbackPointerCopyCount)
        {
            violation("pointer copy count " + text(header.pointerCopyCount) +
                      " exceeds MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT = " + text(MaxCallbackPointerCopyCount));
        }
        for (std::uint32_t index = 0U; index < header.pointerCopyCount; ++index)
        {
            const WirePointerCopy& copy = header.pointerCopies[index];
            if ((std::uint64_t{copy.stackOffset} + copy.byteCount) > stackBytes_)
            {
                violation("pointer copy " + text(index) + " lies outside the stack");
            }
        }
    }

    void LinkTestAccess::close(Link& link) noexcept
    {
        link.closeLocal();
    }

    std::uint32_t LinkTestAccess::mailboxState(const Link& link, const std::uint32_t index) noexcept
    {
        return link.mailboxState(index);
    }

    void LinkTestAccess::setMailboxBits(Link& link, const std::uint32_t index, const std::uint32_t bits) noexcept
    {
        thread::SharedWaitWordRef& word = link.word(index);
        word.value().fetch_or(bits, std::memory_order_acq_rel);
        static_cast<void>(word.wakeAll());
    }

    MessageHeader& LinkTestAccess::message(Link& link, const std::uint32_t index) noexcept
    {
        return link.message(index);
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
