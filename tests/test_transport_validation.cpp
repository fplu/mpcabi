// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The release ring; one malformed field of each validated class, which its receiver answers while the process goes on
// serving; the header-flipping race; the options of the library threads.

#include "support/sanitizer.hpp"
#include "support/transport_harness.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <memory>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/connection.hpp>
#include <mpcabi/rpc/detail/control_block.hpp>
#include <mpcabi/rpc/detail/library_thread.hpp>
#include <mpcabi/rpc/detail/link.hpp>
#include <mpcabi/rpc/detail/listener.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/settings.hpp>
#include <mpcabi/rpc/detail/shared_layout.hpp>
#include <mpcabi/rpc/detail/test_hooks.hpp>
#include <mpcabi/rpc/detail/thread_state.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
    namespace rd = mpcabi::rpc::detail;
    using Clock = std::chrono::steady_clock;
    using mpcabi::detail::LastErrorCode;
    using mpcabi::test::ClientHolder;
    using mpcabi::test::connectClient;
    using mpcabi::test::ConnectionSlot;
    using mpcabi::test::expectFailure;
    using mpcabi::test::expectWithin;
    using mpcabi::test::Gate;
    using mpcabi::test::invoke;
    using mpcabi::test::invokeCallback;
    using mpcabi::test::OpenOnExit;
    using mpcabi::test::ScopedTestHook;
    using mpcabi::test::TestClientHandler;
    using mpcabi::test::TestServer;
    using mpcabi::test::TestServerHandler;
    using mpcabi::test::ThrewOtherException;
    using mpcabi::test::ThrewRemoteError;
    using mpcabi::test::ThrewTransportError;
    using mpcabi::test::Thrown;
    using mpcabi::test::thrownBy;
    using mpcabi::test::waitUntil;

    /// Bound of every wait for an asynchronous effect; generous, because other builds load the machine.
    constexpr std::chrono::seconds Patience{5};

    /// A message kind, set of message flags, state or reject reason that no build knows.
    constexpr std::uint32_t Unknown = 99U;

    using In = mpcabi::rpc::CallReader;
    using Out = mpcabi::rpc::CallWriter;

    /// A handler with "add" (two ints, their sum) and "fail" (throws a std::exception).
    std::shared_ptr<TestServerHandler> makeHandler()
    {
        auto handler = std::make_shared<TestServerHandler>();
        handler->bind("add",
                      [](rd::IncomingRequest&, In& in, Out& out)
                      {
                          const int left = in.read<int>();
                          const int right = in.read<int>();
                          out.write(left + right);
                      });
        handler->bind("fail",
                      [](rd::IncomingRequest&, In&, Out&) { throw std::runtime_error{"boom from the handler"}; });
        return handler;
    }

    /// Release entry `number`, every field derived from it.
    rd::ReleaseEntry releaseEntry(const std::uint64_t number) noexcept
    {
        rd::ReleaseEntry entry{};
        entry.kind = static_cast<std::uint32_t>(number % 7U) + 1U;
        entry.first = number;
        entry.second = ~number;
        entry.third = number * 3U;
        return entry;
    }

    /// The entries a server's watcher handed to onRelease, and how many came on another thread than its onConnect.
    class ReleaseLog final
    {
      public:
        /// onConnect action, on the connection's watcher.
        void connected()
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            watcher_ = std::this_thread::get_id();
        }

        /// onRelease action.
        void record(const rd::ReleaseEntry& entry)
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            entries_.push_back(entry);
            if (std::this_thread::get_id() != watcher_)
            {
                ++offWatcher_;
            }
        }

        std::size_t size() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return entries_.size();
        }

        /// Fails the test unless the log holds releaseEntry(0) to releaseEntry(count - 1) in order, all on the
        /// watcher.
        void expectInOrder(const std::uint64_t count) const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            if ((entries_.size() != count) || (offWatcher_ != 0U))
            {
                throw std::runtime_error{std::to_string(entries_.size()) + " entries arrived, " +
                                         std::to_string(offWatcher_) + " of them off the watcher; expected " +
                                         std::to_string(count) + " on it"};
            }
            for (std::uint64_t number = 0U; number < count; ++number)
            {
                const rd::ReleaseEntry expected = releaseEntry(number);
                const rd::ReleaseEntry& got = entries_[static_cast<std::size_t>(number)];
                if ((got.kind != expected.kind) || (got.first != expected.first) || (got.second != expected.second) ||
                    (got.third != expected.third))
                {
                    throw std::runtime_error{"release entry " + std::to_string(number) + " arrived as entry " +
                                             std::to_string(got.first)};
                }
            }
        }

      private:
        mutable std::mutex mutex_;
        std::thread::id watcher_;
        std::vector<rd::ReleaseEntry> entries_;
        std::size_t offWatcher_ = 0U;
    };

    /// makeHandler() whose watcher fills `log`; with a `gate`, it waits there on entry 0.
    std::shared_ptr<TestServerHandler> makeReleaseHandler(ReleaseLog& log, const std::shared_ptr<Gate>& gate = nullptr)
    {
        std::shared_ptr<TestServerHandler> handler = makeHandler();
        handler->onConnectAction = [&log](const rd::ConnectionInfo&) { log.connected(); };
        handler->onReleaseAction = [&log, gate](const rd::ConnectionInfo&, const rd::ReleaseEntry& entry)
        {
            if ((gate != nullptr) && (entry.first == 0U))
            {
                static_cast<void>(gate->pass());
            }
            log.record(entry);
        };
        return handler;
    }

    /// Posts entries 1 to ReleaseCapacity - 1 after entry 0, which the watcher holds at its gate: the ring is full
    /// then, because the watcher frees the room of a batch only once it handed over the whole batch.
    void fillTheRing(rd::ClientConnection& connection)
    {
        for (std::uint64_t number = 1U; number < rd::ReleaseCapacity; ++number)
        {
            rd::postRelease(connection, releaseEntry(number));
        }
    }

    /// Fails the test unless a new thread gets the right sum from a call on `connection`.
    void expectANewThreadToCall(rd::Connection& connection)
    {
        int sum = 0;
        mpcabi::test::ThreadGroup group;
        group.spawn([&connection, &sum] { sum = invoke<int>(connection, "add", 20, 22); });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
        EXPECT_EQ(sum, 42);
    }

    /// Fails the test unless a new thread connects to `endpoint` and gets the right sum from a call.
    void expectANewClientToCall(const std::string& endpoint)
    {
        int sum = 0;
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [&endpoint, &sum]
            {
                ClientHolder client{connectClient(endpoint)};
                sum = invoke<int>(*client, "add", 20, 22);
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
        EXPECT_EQ(sum, 42);
    }

    /// Fails the test unless the server's responder threads ended and both mailboxes of `link` are closed.
    void expectTheLinkClosed(const rd::Link& link, const TestServer& server)
    {
        expectWithin([&server] { return server.stats().responderThreads == 0U; }, Patience,
                     "the server thread of the broken link ending");
        EXPECT_TRUE((rd::LinkTestAccess::mailboxState(link, 0U) & rd::MailboxClosed) != 0U);
        EXPECT_TRUE((rd::LinkTestAccess::mailboxState(link, 1U) & rd::MailboxClosed) != 0U);
    }

    /// What corruptNextMessage() changes in the next message of its kind, once.
    enum class Corruption : std::uint8_t
    {
        None,

        /// A Return gets an unknown kind.
        ReplyKind,

        /// A Return gets unknown flags.
        ReplyFlags,

        /// A Return gets depth 5.
        ReplyDepth,

        /// The region B of a Return starts past its end.
        ReplyExtents,

        /// A Return carries one pointer copy more than MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT.
        ReplyPointerCopies,

        /// The function name and the callback type name of a FunctionCall lose their terminators.
        RequestNames,

        /// The error text of a Failure loses its terminator.
        FailureText
    };

    std::atomic<Corruption> gCorruption{Corruption::None};

    /// messageWritten hook: applies the armed corruption, as a broken peer would.
    void corruptNextMessage(rd::MessageHeader& header) noexcept
    {
        Corruption corruption = gCorruption.load();
        const rd::MessageKind kind = (corruption == Corruption::RequestNames)  ? rd::MessageKind::FunctionCall
                                     : (corruption == Corruption::FailureText) ? rd::MessageKind::Failure
                                                                               : rd::MessageKind::Return;
        if ((corruption == Corruption::None) || (header.kind != static_cast<std::uint32_t>(kind)) ||
            (!gCorruption.compare_exchange_strong(corruption, Corruption::None)))
        {
            return;
        }
        switch (corruption)
        {
        case Corruption::ReplyKind:
            header.kind = Unknown;
            break;
        case Corruption::ReplyFlags:
            header.flags = Unknown;
            break;
        case Corruption::ReplyDepth:
            header.depth = 5U;
            break;
        case Corruption::ReplyExtents:
            header.regionB.top = header.regionB.bottom + 8U;
            break;
        case Corruption::ReplyPointerCopies:
            header.pointerCopyCount = static_cast<std::uint32_t>(mpcabi::rpc::MaxCallbackPointerCopyCount) + 1U;
            break;
        case Corruption::RequestNames:
            header.functionName.back() = 'n';
            header.callbackTypeName.fill('t');
            break;
        case Corruption::FailureText:
            header.errorText.fill('x');
            break;
        case Corruption::None:
            break;
        }
    }

    /// Arms `corruption` with its hook for its lifetime.
    class ArmedCorruption final
    {
      public:
        explicit ArmedCorruption(const Corruption corruption) noexcept
            : hook_{rd::TestHooks::messageWritten, &corruptNextMessage}
        {
            gCorruption.store(corruption);
        }

        ~ArmedCorruption() noexcept
        {
            gCorruption.store(Corruption::None);
        }

        ArmedCorruption(const ArmedCorruption&) = delete;
        ArmedCorruption& operator=(const ArmedCorruption&) = delete;

        /// Whether a message was corrupted.
        bool fired() const noexcept
        {
            return gCorruption.load() == Corruption::None;
        }

      private:
        ScopedTestHook<rd::TestHooks::MessageWritten> hook_;
    };

    /// Corrupts the reply of a call on a link that served a call already. The call must raise TransportError
    /// ProtocolMismatch naming `part`; then both ends of the link are closed, its server thread ended, and the
    /// connection serves a new thread.
    void expectACorruptReplyToBreakTheLink(const Corruption corruption, const std::string& part,
                                           const char* const prefix)
    {
        const std::string endpoint = mpcabi::test::uniqueEndpoint(prefix);
        TestServer server{endpoint, rd::ServerSettings{}, makeHandler()};
        ClientHolder client{connectClient(endpoint)};
        rd::Connection& connection = rd::asConnection(*client);
        EXPECT_EQ(invoke<int>(connection, "add", 1, 2), 3);
        const std::shared_ptr<rd::Link> link = rd::LinkTestAccess::threadLink(connection);
        EXPECT_TRUE(link != nullptr);
        {
            const ArmedCorruption armed{corruption};
            expectFailure(thrownBy([&connection] { invoke<int>(connection, "add", 2, 3); }), ThrewTransportError,
                          LastErrorCode::ProtocolMismatch, {part}, "a call whose reply is corrupt");
            EXPECT_TRUE(armed.fired());
        }
        expectTheLinkClosed(*link, server);
        expectANewThreadToCall(connection);
        mpcabi::detail::clearLastError();
    }

    /// Whether corruptNextCallLink() changes the next call link.
    std::atomic<bool> gCorruptNextCallLink{false};

    /// A second mapping of the call link that corruptNextCallLink() changed, so the test reads its mailboxes after the
    /// server dropped the link.
    std::mutex gCorruptedLinkMutex;
    mpcabi::os::SharedMemory gCorruptedLink;

    /// linkCreated hook: gives the next call link a serial its request did not announce, and maps it once more.
    void corruptNextCallLink(mpcabi::os::SharedMemory& link) noexcept
    {
        const char* const last = std::strrchr(link.name(), '.');
        if ((last == nullptr) || (last[1] != 'c') || (!gCorruptNextCallLink.exchange(false)))
        {
            return;
        }
        static_cast<rd::LinkHeader*>(link.data())->fields.linkSerial += 1000U;
        try
        {
            mpcabi::os::SharedMemoryOptions options{};
            options.preallocate = false;
            mpcabi::os::SharedMemory mapping = mpcabi::os::SharedMemory::openExisting(link.name(), options);
            const std::lock_guard<std::mutex> lock{gCorruptedLinkMutex};
            gCorruptedLink = std::move(mapping);
        }
        catch (...) // NOLINT(bugprone-empty-catch): the test then finds no mapping and fails
        {
        }
    }

    /// Drops the corruption of call links and the second mapping when destroyed.
    class DropCorruptedLink final
    {
      public:
        DropCorruptedLink() noexcept = default;

        ~DropCorruptedLink() noexcept
        {
            gCorruptNextCallLink.store(false);
            const std::lock_guard<std::mutex> lock{gCorruptedLinkMutex};
            gCorruptedLink = mpcabi::os::SharedMemory{};
        }

        DropCorruptedLink(const DropCorruptedLink&) = delete;
        DropCorruptedLink& operator=(const DropCorruptedLink&) = delete;
    };

    /// Whether corruptNextCallbackLink() changes the next callback link.
    std::atomic<bool> gCorruptNextCallbackLink{false};

    /// linkCreated hook: gives the next callback link a state no build knows, so its callback thread cannot open it.
    void corruptNextCallbackLink(mpcabi::os::SharedMemory& link) noexcept
    {
        const char* const last = std::strrchr(link.name(), '.');
        if ((last != nullptr) && (last[1] == 'b') && gCorruptNextCallbackLink.exchange(false))
        {
            static_cast<rd::LinkHeader*>(link.data())->state.store(Unknown);
        }
    }

    /// Publishes a request with `payload` in link-request slot `index` of `kind` by hand, as a broken peer would, and
    /// rings the watcher that serves it. Returns the sequence of the request.
    std::uint32_t requestByHand(rd::ControlBlock& block, const rd::LinkKind kind, const std::uint32_t index,
                                const rd::LinkRequestPayload& payload)
    {
        rd::LinkRequestSlot& slot = block.requestSlot(kind, index);
        std::uint32_t observed = slot.state.load();
        const std::uint32_t sequence = rd::nextSlotSequence(rd::slotSequence(observed));
        if ((rd::slotState(observed) != static_cast<std::uint32_t>(rd::RequestState::Free)) ||
            (!slot.state.compare_exchange_strong(observed, rd::requestSlotWord(sequence, rd::RequestState::Reserved))))
        {
            throw std::runtime_error{"link request slot " + std::to_string(index) + " is not free"};
        }
        std::memcpy(&slot.payload, &payload, sizeof(payload));
        slot.state.store(rd::requestSlotWord(sequence, rd::RequestState::Requested));
        static_cast<void>(
            rd::ringDoorbell((kind == rd::LinkKind::Call) ? block.serverDoorbell() : block.clientDoorbell()));
        return sequence;
    }

    /// Waits until the request of `sequence` in slot `index` of `kind` was rejected, frees the slot as its initiator
    /// does, and returns the reject reason.
    std::uint32_t rejectionOf(rd::ControlBlock& block, const rd::LinkKind kind, const std::uint32_t index,
                              const std::uint32_t sequence)
    {
        rd::LinkRequestSlot& slot = block.requestSlot(kind, index);
        const std::uint32_t rejected = rd::requestSlotWord(sequence, rd::RequestState::Rejected);
        expectWithin([&slot, rejected] { return slot.state.load() == rejected; }, Patience, "the rejection");
        const std::uint32_t reason = slot.outcome.rejectReason;
        slot.state.store(rd::requestSlotWord(sequence, rd::RequestState::Free));
        return reason;
    }

    /// The accept side, played by the test: rejects a pending connect for an unknown reason. Returns whether one was
    /// pending.
    bool rejectAConnectForAnUnknownReason(rd::ListenerOwner& owner)
    {
        const rd::ListenerScan scan = owner.scan(Clock::now());
        for (std::uint32_t index = 0U; index < rd::ListenerSlotCount; ++index)
        {
            const std::uint32_t observed = owner.slot(index).word.value.load();
            rd::ListenerRequest request{};
            if (((scan.requested & (std::uint64_t{1U} << index)) != 0U) && owner.beginServe(index, observed, request))
            {
                return owner.finishServe(index, observed, static_cast<rd::ConnectRejectReason>(Unknown), 0U);
            }
        }
        return false;
    }

    /// The client connection whose next call-link request rejectALinkForAnUnknownReason() rejects.
    std::atomic<rd::Connection*> gRejectOn{nullptr};

    /// beforeResponderStart hook: rejects the call-link request that the server's watcher claimed for an unknown
    /// reason, as a broken server would, and lets the watcher go on, so its own answer finds the request rejected.
    bool rejectALinkForAnUnknownReason(const rd::LibraryRole role) noexcept
    {
        rd::Connection* const connection =
            (role == rd::LibraryRole::ServerResponder) ? gRejectOn.exchange(nullptr) : nullptr;
        if (connection == nullptr)
        {
            return true;
        }
        rd::ControlBlock& block = connection->controlBlock();
        for (std::uint32_t index = 0U; index < block.layout().maxLinksPerDirection; ++index)
        {
            rd::LinkRequestSlot& slot = block.requestSlot(rd::LinkKind::Call, index);
            std::uint32_t observed = slot.state.load();
            if (rd::slotState(observed) == static_cast<std::uint32_t>(rd::RequestState::Claimed))
            {
                slot.outcome.rejectReason = Unknown;
                static_cast<void>(slot.state.compare_exchange_strong(
                    observed, rd::requestSlotWord(rd::slotSequence(observed), rd::RequestState::Rejected)));
                static_cast<void>(rd::ringDoorbell(block.clientDoorbell()));
                break;
            }
        }
        return true;
    }

    /// Values the flipper writes into kinds, depths, failure codes and counts: valid, edge and garbage ones.
    constexpr std::array<std::uint32_t, 8U> FlipValues{{0U, 1U, 2U, 3U, 4U, 5U, 0x8000U, 0xFFFFFFFFU}};

    /// A store the compiler keeps, as a write of another process is.
    void flip(std::uint32_t& field, const std::uint32_t value) noexcept
    {
        *static_cast<volatile std::uint32_t*>(&field) = value;
    }

    /// A thread that keeps rewriting the kind, depth, extents and counts of the toInitiator header of a link, as a
    /// hostile server would under the client that reads it, until it is destroyed.
    class Flipper final
    {
      public:
        Flipper() : thread_{[this] { run(); }} {}

        ~Flipper() noexcept
        {
            stop_.store(true);
            thread_.join();
        }

        Flipper(const Flipper&) = delete;
        Flipper& operator=(const Flipper&) = delete;

        /// Rewrites the header of `link` from now on, keeping the link mapped meanwhile.
        void follow(std::shared_ptr<rd::Link> link)
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            link_ = std::move(link);
        }

      private:
        void run() noexcept
        {
            std::uint32_t random = 0x9E3779B9U;
            const auto next = [&random]
            {
                // xorshift32
                random ^= random << 13U;
                random ^= random >> 17U;
                random ^= random << 5U;
                return random;
            };
            while (!stop_.load())
            {
                std::shared_ptr<rd::Link> link;
                {
                    const std::lock_guard<std::mutex> lock{mutex_};
                    link = link_;
                }
                if (link == nullptr)
                {
                    std::this_thread::yield();
                    continue;
                }
                rd::MessageHeader& header = rd::LinkTestAccess::message(*link, 1U);
                // Mostly inside the stack, sometimes past it.
                const auto extent = [&next, &link]
                { return next() % (static_cast<std::uint32_t>(link->stackBytes()) + 64U); };
                for (int round = 0; round < 256; ++round)
                {
                    flip(header.kind, FlipValues[next() % FlipValues.size()]);
                    flip(header.depth, FlipValues[next() % FlipValues.size()]);
                    flip(header.failureCode, FlipValues[next() % FlipValues.size()]);
                    flip(header.pointerCopyCount, FlipValues[next() % FlipValues.size()]);
                    flip(header.regionA.top, extent());
                    flip(header.regionA.bottom, extent());
                    flip(header.regionB.top, extent());
                    flip(header.regionB.bottom, extent());
                }
            }
        }

        std::mutex mutex_;
        std::shared_ptr<rd::Link> link_;
        std::atomic<bool> stop_{false};
        std::thread thread_;
    };

    /// What the ThreadOptions hooks saw on the library threads of one side, by LibraryRole.
    struct ThreadLog final
    {
        explicit ThreadLog(const std::size_t stack) noexcept : requestedStack{stack} {}

        std::size_t requestedStack;
        std::array<std::atomic<int>, 6U> starts{};
        std::array<std::atomic<int>, 6U> exits{};

        /// Threads whose stack was smaller than requestedStack.
        std::atomic<int> smallStacks{0};
    };

    std::size_t currentRole() noexcept
    {
        const rd::ThreadState* const state = rd::threadStateIfAny();
        return (state != nullptr) ? static_cast<std::size_t>(state->libraryRole) : 0U;
    }

    void logStart(void* const user) noexcept
    {
        ThreadLog& log = *static_cast<ThreadLog*>(user);
        log.starts[currentRole()].fetch_add(1);
        if (mpcabi::test::currentThreadStackBytes() < log.requestedStack)
        {
            log.smallStacks.fetch_add(1);
        }
    }

    void logExit(void* const user) noexcept
    {
        static_cast<ThreadLog*>(user)->exits[currentRole()].fetch_add(1);
    }

    mpcabi::rpc::ThreadOptions loggedOptions(ThreadLog& log) noexcept
    {
        mpcabi::rpc::ThreadOptions options{};
        options.stackBytes = log.requestedStack;
        options.onStart = &logStart;
        options.onExit = &logExit;
        options.user = &log;
        return options;
    }
} // namespace

TEST(TransportRelease, EntriesArriveInOrderOnTheWatcher)
{
    // More entries than the ring holds, so its indexes wrap and the client waits for room when the watcher lags.
    constexpr std::uint64_t count = rd::ReleaseCapacity + 44U;
    ReleaseLog log;
    const std::string endpoint = mpcabi::test::uniqueEndpoint("rlorder");
    TestServer server{endpoint, rd::ServerSettings{}, makeReleaseHandler(log)};
    ClientHolder client{connectClient(endpoint)};
    {
        std::atomic<bool> posted{false};
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [&client, &posted]
            {
                for (std::uint64_t number = 0U; number < count; ++number)
                {
                    rd::postRelease(*client, releaseEntry(number));
                }
                posted.store(true);
            });
        if (!waitUntil([&posted] { return posted.load(); }, Patience))
        {
            // A lost wake of the poster fails the test instead of hanging it.
            rd::closeConnection(*client);
        }
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    expectWithin([&log] { return log.size() == count; }, Patience, "the watcher taking every entry");
    log.expectInOrder(count);
    EXPECT_EQ(invoke<int>(*client, "add", 1, 2), 3);
}

TEST(TransportRelease, FullRingBlocksUntilConsumed)
{
    ReleaseLog log;
    const auto gate = std::make_shared<Gate>();
    const std::string endpoint = mpcabi::test::uniqueEndpoint("rlfull");
    TestServer server{endpoint, rd::ServerSettings{}, makeReleaseHandler(log, gate)};
    ClientHolder client{connectClient(endpoint)};
    bool held = false;
    bool waited = false;
    bool woken = false;
    {
        std::atomic<bool> posted{false};
        mpcabi::test::ThreadGroup group;
        const OpenOnExit openOnExit{*gate};
        rd::postRelease(*client, releaseEntry(0U));
        held = gate->waitForArrivals(1, Patience);
        fillTheRing(*client);
        group.spawn(
            [&client, &posted]
            {
                rd::postRelease(*client, releaseEntry(rd::ReleaseCapacity));
                posted.store(true);
            });
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
        waited = !posted.load();
        gate->open();
        woken = waitUntil([&posted] { return posted.load(); }, Patience);
        if (!woken)
        {
            // Ends the wait, so the test fails instead of hanging.
            rd::closeConnection(*client);
        }
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE(held);
    EXPECT_TRUE(waited);
    EXPECT_TRUE(woken);
    expectWithin([&log] { return log.size() == (rd::ReleaseCapacity + 1U); }, Patience,
                 "the watcher taking every entry");
    log.expectInOrder(rd::ReleaseCapacity + 1U);
}

TEST(TransportRelease, PostAfterCloseFails)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("rlclosed");
    TestServer server{endpoint, rd::ServerSettings{}, makeHandler()};
    ClientHolder closed{connectClient(endpoint)};
    ClientHolder broken{connectClient(endpoint)};
    rd::postRelease(*closed, releaseEntry(1U));
    expectWithin([&server] { return server.handler().releases.load() == 1; }, Patience, "the watcher taking the entry");
    closed.close();
    expectFailure(thrownBy([&closed] { rd::postRelease(*closed, releaseEntry(2U)); }), ThrewTransportError,
                  LastErrorCode::Closed, {"is closed"}, "a release after close");
    // A connection that the server closed refuses releases too.
    server.release();
    expectWithin([&broken] { return !rd::isOpen(*broken); }, Patience, "the client seeing the stop");
    expectFailure(thrownBy([&broken] { rd::postRelease(*broken, releaseEntry(3U)); }), ThrewTransportError,
                  LastErrorCode::Closed, {"is closed"}, "a release after the server closed");
    EXPECT_EQ(server.handler().releases.load(), 1);
    mpcabi::detail::clearLastError();
}

TEST(TransportRelease, PostBlockedOnAFullRingFailsWhenTheConnectionCloses)
{
    ReleaseLog log;
    const auto gate = std::make_shared<Gate>();
    const std::string endpoint = mpcabi::test::uniqueEndpoint("rlblocked");
    TestServer server{endpoint, rd::ServerSettings{}, makeReleaseHandler(log, gate)};
    ClientHolder client{connectClient(endpoint)};
    Thrown blocked{};
    bool held = false;
    bool waited = false;
    bool woken = false;
    {
        std::atomic<bool> returned{false};
        mpcabi::test::ThreadGroup group;
        const OpenOnExit openOnExit{*gate};
        rd::postRelease(*client, releaseEntry(0U));
        held = gate->waitForArrivals(1, Patience);
        fillTheRing(*client);
        group.spawn(
            [&client, &blocked, &returned]
            {
                blocked = thrownBy([&client] { rd::postRelease(*client, releaseEntry(rd::ReleaseCapacity)); });
                returned.store(true);
            });
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
        waited = !returned.load();
        // The watcher still holds entry 0: only the close can end the wait.
        rd::closeConnection(*client);
        woken = waitUntil([&returned] { return returned.load(); }, std::chrono::seconds{1});
        gate->open();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE(held);
    EXPECT_TRUE(waited);
    EXPECT_TRUE(woken);
    expectFailure(blocked, ThrewTransportError, LastErrorCode::Closed, {"is closed"}, "the post waiting for room");
    expectWithin([&server] { return server.stats().connections == 0U; }, Patience, "the server closing its side");
    mpcabi::detail::clearLastError();
}

TEST(TransportValidation, UnknownMessageKindBreaksTheLink)
{
    expectACorruptReplyToBreakTheLink(Corruption::ReplyKind, "message kind " + std::to_string(Unknown) + " is unknown",
                                      "vakind");
}

TEST(TransportValidation, UnknownMessageFlagsBreakTheLink)
{
    expectACorruptReplyToBreakTheLink(Corruption::ReplyFlags,
                                      "message flags " + std::to_string(Unknown) + " hold unknown bits", "vaflags");
}

TEST(TransportValidation, UnexpectedDepthBreaksTheLink)
{
    expectACorruptReplyToBreakTheLink(Corruption::ReplyDepth, "at depth 5 arrived while the reply at depth 1 was due",
                                      "vadepth");
}

TEST(TransportValidation, InvalidExtentsBreakTheLink)
{
    expectACorruptReplyToBreakTheLink(Corruption::ReplyExtents, "region B", "vaextents");
}

TEST(TransportValidation, PointerCopyCountAboveTheLimitBreaksTheLink)
{
    expectACorruptReplyToBreakTheLink(Corruption::ReplyPointerCopies, "exceeds MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT",
                                      "vacopies");
}

TEST(TransportValidation, UnterminatedStringsAreCut)
{
    // The receiver ends each string at the last byte of its field. The server finds the function under the cut name,
    // although the name field runs into a callback type name without a terminator; the client reads exactly the cut
    // error text. Neither is a protocol violation.
    const std::string name(mpcabi::rpc::MaxFunctionNameBytes - 1U, 'n');
    const std::shared_ptr<TestServerHandler> handler = makeHandler();
    handler->bind(name, [](rd::IncomingRequest& request, In&, Out& out)
                  { out.write(static_cast<std::uint32_t>(std::strlen(request.request.callbackTypeName))); });
    const std::string endpoint = mpcabi::test::uniqueEndpoint("vastrings");
    TestServer server{endpoint, rd::ServerSettings{}, handler};
    ClientHolder client{connectClient(endpoint)};
    {
        const ArmedCorruption armed{Corruption::RequestNames};
        EXPECT_EQ(invoke<std::uint32_t>(*client, name.c_str()),
                  static_cast<std::uint32_t>(mpcabi::rpc::MaxCallbackTypeNameBytes - 1U));
        EXPECT_TRUE(armed.fired());
    }
    Thrown thrown{};
    {
        const ArmedCorruption armed{Corruption::FailureText};
        thrown = thrownBy([&client] { invoke<void>(*client, "fail"); });
        EXPECT_TRUE(armed.fired());
    }
    const std::string text = "failed on the peer: " + std::string(rd::ErrorTextBytes - 1U, 'x');
    expectFailure(thrown, ThrewRemoteError, LastErrorCode::Remote, {text}, "a failure whose text has no terminator");
    EXPECT_EQ(thrown.message.compare(thrown.message.size() - text.size(), text.size(), text), 0);
    EXPECT_EQ(server.stats().responderThreads, 1U);
    expectANewThreadToCall(rd::asConnection(*client));
    mpcabi::detail::clearLastError();
}

TEST(TransportValidation, UnknownMailboxBitsBreakTheLink)
{
    constexpr std::uint32_t unknownBit = 8U;
    const std::string endpoint = mpcabi::test::uniqueEndpoint("vabits");
    TestServer server{endpoint, rd::ServerSettings{}, makeHandler()};
    ClientHolder client{connectClient(endpoint)};
    rd::Connection& connection = rd::asConnection(*client);

    // The idle server thread wakes to an unknown bit in its mailbox: it closes the link and ends. Nothing was sent on
    // the closed link, so the next call goes on a new one.
    EXPECT_EQ(invoke<int>(connection, "add", 1, 2), 3);
    const std::shared_ptr<rd::Link> first = rd::LinkTestAccess::threadLink(connection);
    EXPECT_TRUE(first != nullptr);
    rd::LinkTestAccess::setMailboxBits(*first, 0U, unknownBit);
    expectTheLinkClosed(*first, server);
    EXPECT_EQ(server.stats().brokenLinks, 1U);
    EXPECT_EQ(invoke<int>(connection, "add", 3, 4), 7);

    // The calling thread finds one in the mailbox of its reply.
    const std::shared_ptr<rd::Link> second = rd::LinkTestAccess::threadLink(connection);
    EXPECT_TRUE((second != nullptr) && (second != first));
    rd::LinkTestAccess::setMailboxBits(*second, 1U, unknownBit);
    expectFailure(thrownBy([&connection] { invoke<int>(connection, "add", 5, 6); }), ThrewTransportError,
                  LastErrorCode::ProtocolMismatch, {"holds the unknown state"}, "a reply mailbox with an unknown bit");
    expectTheLinkClosed(*second, server);
    expectANewThreadToCall(connection);
    mpcabi::detail::clearLastError();
}

TEST(TransportValidation, FullIsDeliveredBeforeClosed)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("vafull");
    TestServer server{endpoint, rd::ServerSettings{}, makeHandler()};
    ClientHolder client{connectClient(endpoint)};
    rd::Connection& connection = rd::asConnection(*client);
    EXPECT_EQ(invoke<int>(connection, "add", 1, 2), 3);
    const std::shared_ptr<rd::Link> link = rd::LinkTestAccess::threadLink(connection);
    EXPECT_TRUE(link != nullptr);

    // A request sent by hand; the link closes while the server thread's reply waits in its mailbox.
    rd::CallStacks stacks{link->stackBytes()};
    mpcabi::rpc::CallWriter writer{stacks.arguments, nullptr};
    writer.write(20);
    writer.write(22);
    const rd::OutgoingMessage request{rd::MessageKind::FunctionCall,
                                      1U,
                                      0U,
                                      0U,
                                      rd::FailureCode::None,
                                      0U,
                                      "add",
                                      nullptr,
                                      nullptr,
                                      0U,
                                      nullptr,
                                      &stacks.arguments,
                                      nullptr};
    EXPECT_TRUE(link->send(rd::LinkSide::Initiator, request) == rd::SendResult::Sent);
    expectWithin([&link] { return (rd::LinkTestAccess::mailboxState(*link, 1U) & rd::MailboxFull) != 0U; }, Patience,
                 "the reply");
    rd::LinkTestAccess::close(*link);

    // The reply comes first, then the close.
    rd::MessageHeader snapshot{};
    std::uint32_t observed = 0U;
    EXPECT_TRUE(link->receive(rd::LinkSide::Initiator, snapshot, observed, Clock::time_point::max(), false) ==
                rd::ReceiveResult::Message);
    EXPECT_EQ(observed, rd::MailboxFull | rd::MailboxClosed);
    link->readRegion(rd::LinkSide::Initiator, snapshot.regionB, true, stacks.result);
    link->consume(rd::LinkSide::Initiator);
    mpcabi::rpc::CallReader reader{stacks.result, nullptr};
    EXPECT_EQ(reader.read<int>(), 42);
    EXPECT_TRUE(link->receive(rd::LinkSide::Initiator, snapshot, observed, Clock::time_point::max(), false) ==
                rd::ReceiveResult::Closed);
    expectTheLinkClosed(*link, server);
    expectANewThreadToCall(connection);
}

TEST(TransportValidation, LinkHeaderMismatchFailsTheOpen)
{
    // The server thread of the link waits for the first message until the handshake timeout.
    rd::ServerSettings settings{};
    settings.handshakeTimeout = std::chrono::milliseconds{300};
    const std::string endpoint = mpcabi::test::uniqueEndpoint("valinkhdr");
    TestServer server{endpoint, settings, makeHandler()};
    ClientHolder client{connectClient(endpoint)};
    const DropCorruptedLink dropOnExit;
    {
        const ScopedTestHook<rd::TestHooks::LinkCreated> hook{rd::TestHooks::linkCreated, &corruptNextCallLink};
        gCorruptNextCallLink.store(true);
        expectFailure(thrownBy([&client] { invoke<int>(*client, "add", 1, 2); }), ThrewTransportError,
                      LastErrorCode::ProtocolMismatch, {"linkSerial is"}, "a call link with another serial");
    }
    // Nobody attached the link: at its deadline the server thread abandons it, which closes both mailboxes, and ends.
    expectWithin([&server] { return server.stats().responderThreads == 0U; }, Patience,
                 "the server thread of the abandoned link ending");
    {
        const std::lock_guard<std::mutex> lock{gCorruptedLinkMutex};
        EXPECT_TRUE(gCorruptedLink.valid());
        const std::uint64_t mailboxBytes = rd::mailboxBytesFor(rd::negotiatedStackBytes(rd::asConnection(*client)));
        for (const std::uint64_t mailbox : {std::uint64_t{0U}, mailboxBytes})
        {
            const auto* const line = reinterpret_cast<const rd::WordLine*>(
                static_cast<const unsigned char*>(gCorruptedLink.data()) + sizeof(rd::LinkHeader) + mailbox);
            EXPECT_TRUE((line->word.value.load() & rd::MailboxClosed) != 0U);
        }
    }
    expectANewThreadToCall(rd::asConnection(*client));
    mpcabi::detail::clearLastError();
}

TEST(TransportValidation, MalformedRequestSlotIsRejected)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("vaslot");
    TestServer server{endpoint, rd::ServerSettings{}, makeHandler()};
    ClientHolder client{connectClient(endpoint)};
    rd::ControlBlock& block = rd::asConnection(*client).controlBlock();
    const std::uint32_t index = block.layout().maxLinksPerDirection - 1U;
    constexpr auto invalid = static_cast<std::uint32_t>(rd::LinkRejectReason::InvalidRequest);
    const rd::LinkRequestPayload callback{static_cast<std::uint32_t>(rd::LinkKind::Callback), 0U, 0U};

    // A call-link request that names a callback link: the server's watcher refuses it.
    EXPECT_EQ(rejectionOf(block, rd::LinkKind::Call, index, requestByHand(block, rd::LinkKind::Call, index, callback)),
              invalid);
    // A callback-link request without a link serial, as a broken server would publish it: the client's watcher
    // refuses it.
    EXPECT_EQ(rejectionOf(block, rd::LinkKind::Callback, index,
                          requestByHand(block, rd::LinkKind::Callback, index, callback)),
              invalid);
    EXPECT_EQ(server.stats().responderThreads, 0U);
    EXPECT_EQ(rd::clientStats(*client).responderThreads, 0U);
    expectANewThreadToCall(rd::asConnection(*client));
}

TEST(TransportValidation, UnknownRejectReasonIsAProtocolError)
{
    // In the listener result: this thread plays the accept side and answers a connect with an unknown reason.
    const std::string endpoint = mpcabi::test::uniqueEndpoint("vareason");
    const std::string unknown = std::to_string(Unknown);
    {
        const auto owner =
            rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
        Thrown refused{};
        bool answered = false;
        {
            mpcabi::test::ThreadGroup group;
            group.spawn([&endpoint, &refused]
                        { refused = thrownBy([&endpoint] { static_cast<void>(connectClient(endpoint)); }); });
            answered = waitUntil([&owner] { return rejectAConnectForAnUnknownReason(*owner); }, Patience);
            group.joinAll();
            mpcabi::test::expectNoWorkerFailure(group);
        }
        EXPECT_TRUE(answered);
        expectFailure(refused, ThrewTransportError, LastErrorCode::ProtocolMismatch,
                      {"sent the unknown reject reason " + unknown}, "a connect rejected for an unknown reason");
    }

    // In a link-request outcome.
    TestServer server{endpoint, rd::ServerSettings{}, makeHandler()};
    ClientHolder client{connectClient(endpoint)};
    {
        const ScopedTestHook<rd::TestHooks::BeforeResponderStart> hook{rd::TestHooks::beforeResponderStart,
                                                                       &rejectALinkForAnUnknownReason};
        gRejectOn.store(&rd::asConnection(*client));
        expectFailure(thrownBy([&client] { invoke<int>(*client, "add", 1, 2); }), ThrewTransportError,
                      LastErrorCode::ProtocolMismatch,
                      {"rejected a call link request for the unknown reason " + unknown},
                      "a call link rejected for an unknown reason");
        EXPECT_TRUE(gRejectOn.exchange(nullptr) == nullptr);
    }
    // The server thread started for the request finds its link closed and ends.
    expectWithin([&server] { return server.stats().responderThreads == 0U; }, Patience,
                 "the server thread of the rejected request ending");
    expectANewThreadToCall(rd::asConnection(*client));
    mpcabi::detail::clearLastError();
}

TEST(TransportValidation, MalformedListenerSlotIsLeftAloneOrReclaimed)
{
    constexpr std::chrono::milliseconds period{50};
    rd::ServerSettings settings{};
    settings.livenessPeriod = period;
    const std::string endpoint = mpcabi::test::uniqueEndpoint("valistener");
    TestServer server{endpoint, settings, makeHandler()};
    mpcabi::os::SharedMemory listener = mpcabi::test::mapListener(endpoint);
    constexpr std::uint32_t index = 5U;
    std::atomic<std::uint32_t>& word = rd::listenerSlotAt(listener.data(), index).word.value;
    const std::uint32_t sequence = rd::slotSequence(word.load());
    const std::uint32_t unknown = rd::makeSlotWord(sequence, Unknown);
    {
        // A slot in an unknown state whose claimant is alive.
        mpcabi::test::TokenHolder holder{listener, rd::claimantRole(index)};
        EXPECT_TRUE(holder.held());
        word.store(unknown);
        // A connect rings the doorbell; the accept thread then watches the slot and probes its token every period.
        expectANewClientToCall(endpoint);
        std::this_thread::sleep_for(6 * period);
        EXPECT_EQ(word.load(), unknown);
    }
    // Once the claimant is gone, the next probe reclaims the slot.
    const std::uint32_t reclaimed = rd::listenerSlotWord(rd::nextSlotSequence(sequence), rd::ListenerSlotState::Free);
    expectWithin([&word, reclaimed] { return word.load() == reclaimed; }, Patience, "the reclaim of the slot");

    // A request whose stack bound is below 64 bytes is rejected as invalid.
    rd::ListenerClient claimant =
        rd::ListenerClient::open(endpoint.c_str(), Clock::now() + Patience, mpcabi::os::ObjectAccess{});
    static_cast<void>(claimant.claim());
    EXPECT_TRUE(claimant.confirmClaim());
    claimant.request(rd::processRecord(), 32U);
    expectFailure(thrownBy([&claimant] { claimant.waitForResult(Clock::now() + Patience); }), ThrewTransportError,
                  LastErrorCode::ProtocolMismatch, {"found the connect request invalid"}, "a stack bound below 64");
    expectANewClientToCall(endpoint);
    mpcabi::detail::clearLastError();
}

TEST(TransportValidation, ListenerLayoutMismatchFailsTheConnect)
{
    // A published listener that no server owns, with half the slots. Declared first, so that it goes last.
    const std::string endpoint = mpcabi::test::uniqueEndpoint("valayout");
    mpcabi::os::SharedMemory stale = mpcabi::test::createStaleListener(endpoint, 0x0123456789ABCDEFULL);
    static_cast<rd::ListenerHeader*>(stale.data())->fields.slotCount = rd::ListenerSlotCount / 2U;

    // The client takes it for a listener being set up and retries until its deadline.
    rd::ConnectSettings settings{};
    settings.handshakeTimeout = std::chrono::milliseconds{200};
    expectFailure(thrownBy([&endpoint, &settings] { static_cast<void>(connectClient(endpoint, settings)); }),
                  ThrewTransportError, LastErrorCode::Timeout,
                  {"slotCount is " + std::to_string(rd::ListenerSlotCount / 2U)},
                  "a connect to a listener of another layout");
    // A server takes the object over and lays it out again.
    TestServer server{endpoint, rd::ServerSettings{}, makeHandler()};
    expectANewClientToCall(endpoint);
    mpcabi::detail::clearLastError();
}

TEST(TransportValidation, UnknownAttachStateAbandonsTheConnection)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("vaattach");
    TestServer server{endpoint, rd::ServerSettings{}, makeHandler()};
    // A client writes an unknown attach state instead of attaching, then rings the server's watcher.
    const mpcabi::test::AcceptedConnect accepted = mpcabi::test::acceptThroughTheListener(endpoint);
    rd::ControlBlock block =
        rd::ControlBlock::open(endpoint.c_str(), accepted.nonce, accepted.connectionId, mpcabi::os::ObjectAccess{});
    block.header().attach.state.store(Unknown);
    static_cast<void>(rd::ringDoorbell(block.serverDoorbell()));
    // The watcher counts it as abandoned: it closes the connection without onConnect and tells the client so.
    expectWithin([&server] { return server.stats().connections == 0U; }, Patience, "the server closing the connection");
    EXPECT_TRUE((block.clientDoorbell().value().load() & rd::DoorbellClosed) != 0U);
    EXPECT_EQ(server.handler().connects.load(), 0);
    expectANewClientToCall(endpoint);
}

TEST(TransportValidation, CallbackLinkOpenFailureRejectsTheRequest)
{
    ConnectionSlot slot;
    const std::shared_ptr<TestServerHandler> handler = makeHandler();
    handler->bind("keep", [&slot](rd::IncomingRequest& request, In&, Out&) { slot.keep(request.core); });
    const std::string endpoint = mpcabi::test::uniqueEndpoint("vacallback");
    TestServer server{endpoint, rd::ServerSettings{}, handler};
    const auto clientHandler = std::make_shared<TestClientHandler>();
    clientHandler->bind("seven", [](rd::IncomingRequest&, In&, Out& out) { out.write(7); });
    ClientHolder client{connectClient(endpoint, rd::ConnectSettings{}, clientHandler)};
    rd::setCallbacksReady(*client);
    invoke<void>(*client, "keep");
    const std::shared_ptr<rd::Connection> connection = slot.get();
    EXPECT_TRUE(connection != nullptr);

    // A server thread's callback link that its callback thread cannot open: the request is rejected as invalid.
    Thrown refused{};
    {
        const ScopedTestHook<rd::TestHooks::LinkCreated> hook{rd::TestHooks::linkCreated, &corruptNextCallbackLink};
        gCorruptNextCallbackLink.store(true);
        mpcabi::test::ThreadGroup group;
        group.spawn([&connection, &refused]
                    { refused = thrownBy([&connection] { invokeCallback<int>(*connection, "seven"); }); });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    gCorruptNextCallbackLink.store(false);
    expectFailure(refused, ThrewTransportError, LastErrorCode::ProtocolMismatch,
                  {"refused a callback link request as invalid"}, "a callback link that cannot be opened");
    expectWithin([&client] { return rd::clientStats(*client).responderThreads == 0U; }, Patience,
                 "the callback thread ending");
    expectWithin([&server] { return server.stats().callbackLinks == 0U; }, Patience, "the callback link closing");
    // The callback of a new server thread works.
    int value = 0;
    {
        mpcabi::test::ThreadGroup group;
        group.spawn([&connection, &value] { value = invokeCallback<int>(*connection, "seven"); });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(value, 7);
    mpcabi::detail::clearLastError();
}

TEST(TransportValidation, ReleaseTailBeyondCapacityClosesTheConnection)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("vatail");
    TestServer server{endpoint, rd::ServerSettings{}, makeHandler()};
    ClientHolder client{connectClient(endpoint)};
    // A tail more entries ahead of the head than the ring holds, as a broken client would write it.
    rd::ControlBlock& block = rd::asConnection(*client).controlBlock();
    block.header().releaseTail.value.store(rd::ReleaseCapacity + 1U);
    static_cast<void>(rd::ringDoorbell(block.serverDoorbell()));
    // The server's watcher reads no entry and closes the connection; the client sees the close.
    expectWithin([&client] { return !rd::isOpen(*client); }, Patience, "the client seeing the close");
    expectWithin([&server] { return server.stats().connections == 0U; }, Patience, "the server closing its side");
    EXPECT_EQ(server.handler().releases.load(), 0);
    expectANewClientToCall(endpoint);
}

TEST(TransportValidation, ReleaseHeadBeyondTailClosesTheConnection)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("vahead");
    TestServer server{endpoint, rd::ServerSettings{}, makeHandler()};
    ClientHolder client{connectClient(endpoint)};
    // A head past the client's tail, as a broken server would write it.
    rd::asConnection(*client).controlBlock().header().releaseHead.value.store(5U);
    expectFailure(thrownBy([&client] { rd::postRelease(*client, releaseEntry(1U)); }), ThrewTransportError,
                  LastErrorCode::ProtocolMismatch, {"release ring head", "the connection is closed"},
                  "a release after the server moved the head");
    EXPECT_EQ(static_cast<int>(rd::asConnection(*client).state()), static_cast<int>(rd::ConnectionState::Closed));
    expectWithin([&server] { return server.stats().connections == 0U; }, Patience, "the server closing its side");
    EXPECT_EQ(server.handler().releases.load(), 0);
    expectANewClientToCall(endpoint);
    mpcabi::detail::clearLastError();
}

TEST(TransportValidation, HeaderFlippingRaceStaysInBounds)
{
    // While a client thread calls, a flipper rewrites the headers of its replies. The client validates a copy of each
    // header, so every call returns or throws an RpcError, and nothing is read out of bounds (ASan, UBSan). The client
    // handler binds no function: a header that turns into a nested request gets a failure.
#if defined(MPCABI_TEST_THREAD_SANITIZER_BUILD)
    GTEST_SKIP() << "the flipper races the client's reads on purpose";
#endif
    const std::string endpoint = mpcabi::test::uniqueEndpoint("vaflip");
    TestServer server{endpoint, rd::ServerSettings{}, makeHandler()};
    ClientHolder client{connectClient(endpoint)};
    rd::Connection& connection = rd::asConnection(*client);
    for (int iteration = 0; iteration < 20; ++iteration)
    {
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [&connection, &group]
            {
                Flipper flipper;
                for (int call = 0; call < 20; ++call)
                {
                    const Thrown thrown = thrownBy([&connection, call] { invoke<int>(connection, "add", call, 1); });
                    group.check(thrown.kind != ThrewOtherException,
                                "a call threw an exception that is not an RpcError");
                    // A broken link is replaced at the next call; the flipper follows.
                    flipper.follow(rd::LinkTestAccess::threadLink(connection));
                }
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    expectANewThreadToCall(connection);
}

TEST(TransportValidation, ThreadOptionsReachLibraryThreads)
{
    // A stack 2 MiB above the default shows that the option applies (see
    // LibraryThreadsAreNamedBlockSignalsAndRunHooks).
    std::size_t defaultStack = 0U;
    {
        rd::LibraryThread probe{rd::LibraryRole::None, 0U, mpcabi::rpc::ThreadOptions{},
                                [&defaultStack] { defaultStack = mpcabi::test::currentThreadStackBytes(); }};
        probe.join();
    }
    EXPECT_TRUE(defaultStack > 0U);
    ThreadLog serverLog{defaultStack + (std::size_t{2U} << 20U)};
    ThreadLog clientLog{defaultStack + (std::size_t{2U} << 20U)};
    rd::ServerSettings serverSettings{};
    serverSettings.threadOptions = loggedOptions(serverLog);
    rd::ConnectSettings connectSettings{};
    connectSettings.threadOptions = loggedOptions(clientLog);
    ConnectionSlot slot;
    const std::shared_ptr<TestServerHandler> handler = makeHandler();
    handler->bind("keep", [&slot](rd::IncomingRequest& request, In&, Out&) { slot.keep(request.core); });
    const auto clientHandler = std::make_shared<TestClientHandler>();
    clientHandler->bind("seven", [](rd::IncomingRequest&, In&, Out& out) { out.write(7); });
    const std::string endpoint = mpcabi::test::uniqueEndpoint("vathreads");
    {
        // The accept thread, N, the S_T of this thread's call link, M, and the D_E of a server thread's callback.
        TestServer server{endpoint, serverSettings, handler};
        ClientHolder client{connectClient(endpoint, connectSettings, clientHandler)};
        rd::setCallbacksReady(*client);
        invoke<void>(*client, "keep");
        int value = 0;
        {
            mpcabi::test::ThreadGroup group;
            group.spawn([&slot, &value] { value = invokeCallback<int>(*slot.get(), "seven"); });
            group.joinAll();
            mpcabi::test::expectNoWorkerFailure(group);
        }
        EXPECT_EQ(value, 7);
        // Both join every library thread they started, after its onExit ran.
        client.close();
        server.release();
    }
    using Role = rd::LibraryRole;
    for (const Role role :
         {Role::Accept, Role::ServerWatcher, Role::ServerResponder, Role::ClientWatcher, Role::ClientResponder})
    {
        const bool onServer =
            (role == Role::Accept) || (role == Role::ServerWatcher) || (role == Role::ServerResponder);
        const ThreadLog& own = onServer ? serverLog : clientLog;
        const ThreadLog& other = onServer ? clientLog : serverLog;
        const auto index = static_cast<std::size_t>(role);
        EXPECT_TRUE(own.starts[index].load() >= 1);
        EXPECT_EQ(own.exits[index].load(), own.starts[index].load());
        EXPECT_EQ(other.starts[index].load(), 0);
    }
    EXPECT_EQ(serverLog.smallStacks.load(), 0);
    EXPECT_EQ(clientLog.smallStacks.load(), 0);
}
