// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/liveness.hpp>
#include <mpcabi/rpc/detail/connection.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/link.hpp>
#include <mpcabi/rpc/detail/listener.hpp>
#include <mpcabi/rpc/detail/names.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/test_hooks.hpp>
#include <mpcabi/rpc/detail/thread_state.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/thread/peer_wait.hpp>
#include <mpcabi/thread/wait_word.hpp>
#include <string>
#include <utility>
#include <vector>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        using mpcabi::detail::LastErrorCode;
        using Clock = std::chrono::steady_clock;

        constexpr auto AttachPending = static_cast<std::uint32_t>(AttachState::Pending);
        constexpr auto AttachAttached = static_cast<std::uint32_t>(AttachState::Attached);
        constexpr auto AttachAbandoned = static_cast<std::uint32_t>(AttachState::Abandoned);

        /// What the accept thread answered to a connect request.
        struct AcceptedConnect final
        {
            std::uint64_t nonce;
            std::uint32_t connectionId;
        };

        /// Connects: waits for the listener, claims a slot, requests a connection and waits for
        /// the accept thread's answer. The ListenerClient stays on this thread, which holds its claimant token.
        AcceptedConnect requestConnection(const char* const endpoint, const ConnectSettings& settings,
                                          const Clock::time_point deadline)
        {
            for (;;)
            {
                ListenerClient listener = ListenerClient::open(endpoint, deadline, settings.access);
                static_cast<void>(listener.claim());
                if (listener.confirmClaim())
                {
                    try
                    {
                        listener.request(processRecord(), static_cast<std::uint32_t>(MaxStackBytes));
                        listener.waitForResult(deadline);
                        const std::uint64_t nonce = listener.nonce();
                        return AcceptedConnect{nonce, listener.finish()};
                    }
                    catch (const TransportError& error)
                    {
                        // Rethrown unless a takeover revoked the slot (Linux wakes this thread at once): such a
                        // request is never served.
                        if ((error.code() != LastErrorCode::Timeout) || (!listener.restarted()))
                        {
                            throw;
                        }
                    }
                }
                // The server restarted or was taken over: start over with its new listener while the deadline allows.
                if (Clock::now() >= deadline)
                {
                    fail<TransportError>(LastErrorCode::Timeout,
                                         std::string{"the listener of endpoint "} + endpoint +
                                             " restarted while this client connected, until the handshake timeout");
                }
            }
        }

        /// Marks a pending attach Abandoned and rings N, which then closes the connection at once instead of at its
        /// attach deadline.
        void abandonPendingAttach(ControlBlock& block) noexcept
        {
            std::uint32_t pending = AttachPending;
            if (block.header().attach.state.compare_exchange_strong(pending, AttachAbandoned,
                                                                    std::memory_order_acq_rel))
            {
                static_cast<void>(ringDoorbell(block.serverDoorbell()));
            }
        }

        /// Wakes a client that waits for room in the release ring, so it sees the connection closing.
        void wakeReleasePoster(ControlBlock& block) noexcept
        {
            thread::SharedWaitWordRef& space = block.releaseSpace();
            space.value().fetch_add(1U, std::memory_order_acq_rel);
            static_cast<void>(space.wakeOne());
        }

        /// Rejects the claimed callback-link request of slot `index` with `reason`, then rings the server, whose
        /// watcher relays the outcome to the waiting server thread. A request the server abandoned meanwhile is freed.
        void rejectCallbackRequest(ControlBlock& block, const std::uint32_t index, const std::uint32_t sequence,
                                   const LinkRejectReason reason) noexcept
        {
            LinkRequestSlot& slot = block.requestSlot(LinkKind::Callback, index);
            // Read by the server thread once it sees Rejected.
            slot.outcome.rejectReason = static_cast<std::uint32_t>(reason);
            std::uint32_t expected = requestSlotWord(sequence, RequestState::Claimed);
            if (slot.state.compare_exchange_strong(expected, requestSlotWord(sequence, RequestState::Rejected),
                                                   std::memory_order_acq_rel))
            {
                static_cast<void>(ringDoorbell(block.serverDoorbell()));
            }
            else
            {
                freeAbandonedRequest(slot, expected, sequence);
            }
        }
    } // namespace

    struct ClientConnection::CallbackResponder final
    {
        CallbackResponder(const std::uint32_t index, const std::uint32_t sequence, const std::uint32_t serial) noexcept
            : requestIndex{index}, requestSequence{sequence}, linkSerial{serial}, finished{false}, thread{}
        {
        }

        /// Callback-link request slot that announced the link; slot i is link index i.
        std::uint32_t requestIndex;

        /// Sequence of that slot's word from Claimed on.
        std::uint32_t requestSequence;

        /// Serial the server gave the link it created.
        std::uint32_t linkSerial;

        /// Set by D_E as its last use of the record; M then joins it.
        std::atomic<bool> finished;

        /// D_E; joined by M once finished, or by close().
        LibraryThread thread;
    };

    ClientConnection::ClientConnection(const std::uint64_t serial, ControlBlock&& controlBlock,
                                       const ConnectSettings& settings, std::shared_ptr<ClientHandler> handler,
                                       const ProcessRecord& server)
        : Connection{serial, std::move(controlBlock)},
          securityDescriptor_{
              (settings.access.windowsSecurityDescriptor != nullptr) ? settings.access.windowsSecurityDescriptor : ""},
          settings_{settings}, handler_{std::move(handler)}, server_{server}, context_{nullptr}, watcher_{},
          stopWatcher_{false}, callbackResponders_{}, libraryThreads_{0U}, responderThreads_{0U}, postMutex_{},
          releaseTail_{0U}
    {
        // The caller's string goes once connect() returns; M takes its token with this copy.
        if (settings.access.windowsSecurityDescriptor != nullptr)
        {
            settings_.access.windowsSecurityDescriptor = securityDescriptor_.c_str();
        }
    }

    ClientConnection::~ClientConnection() noexcept = default;

    void ClientConnection::startWatcher()
    {
        const auto ready = std::make_shared<std::promise<void>>();
        std::future<void> started = ready->get_future();
        const std::shared_ptr<ClientConnection> self = std::static_pointer_cast<ClientConnection>(shared_from_this());
        watcher_ = LibraryThread{LibraryRole::ClientWatcher, serial_, settings_.threadOptions,
                                 [self, ready] { self->runWatcher(*ready); }};
        libraryThreads_.fetch_add(1U, std::memory_order_acq_rel);
        started.get();
    }

    void ClientConnection::attach()
    {
        ControlBlockHeader& header = controlBlock_.header();
        // N reads the record after it sees Attached; its peer watch uses it.
        header.attach.client = processRecord();
        std::uint32_t pending = AttachPending;
        if (!header.attach.state.compare_exchange_strong(pending, AttachAttached, std::memory_order_acq_rel))
        {
            if (pending == AttachAbandoned)
            {
                fail<TransportError>(LastErrorCode::Timeout, std::string{"the server gave connection "} +
                                                                 controlBlock_.name().c_str() +
                                                                 " up before this client attached");
            }
            fail<TransportError>(LastErrorCode::ProtocolMismatch,
                                 std::string{"control block "} + controlBlock_.name().c_str() +
                                     " holds the unknown attach state " + std::to_string(pending));
        }
        // A failed ring leaves N to see the attach at its deadline, where it serves an attached client all the same.
        static_cast<void>(ringDoorbell(controlBlock_.serverDoorbell()));
    }

    void ClientConnection::abandonAttach() noexcept
    {
        abandonPendingAttach(controlBlock_);
    }

    void ClientConnection::close() noexcept
    {
        // A fork child leaves the parent's connection alone.
        if (forkGeneration_ != currentForkGeneration())
        {
            return;
        }
        std::vector<std::shared_ptr<Link>> links;
        {
            std::unique_lock<thread::LocalMutex> lock{mutex_};
            if (state_ == ConnectionState::Closed)
            {
                return;
            }
            if (state_ == ConnectionState::Closing)
            {
                // M and the callback threads never wait for a close that waits for them.
                if (!onOwnThread())
                {
                    changed_.wait(lock, [this] { return state_ == ConnectionState::Closed; });
                }
                return;
            }
            state_ = ConnectionState::Closing;
            links.swap(links_);
        }
        changed_.notify_all();
        // Link creations in flight fail.
        static_cast<void>(sweepRequests(
            LinkKind::Call, requestStateBit(RequestState::Requested) | requestStateBit(RequestState::Claimed),
            RequestState::Abandoned, LinkRejectReason::None));
        notifyRelay();
        // The server stops creating callback links and closes its side.
        static_cast<void>(closeDoorbell(controlBlock_.serverDoorbell()));
        // No callback thread starts once M is stopped.
        stopWatcher();
        // Calls blocked on the links fail, the server threads paired with call links end, and the callback threads
        // leave once their handler returned.
        closeLinks(links);
        links.clear();
        wakeReleasePoster(controlBlock_);
        joinCallbackResponders();
        if (ThreadState* const state = threadStateIfAny())
        {
            // The calling thread forgets its link and stacks of the connection.
            static_cast<void>(forgetConnection(*state, serial_));
        }
        {
            const thread::LocalMutexGuard lock{mutex_};
            state_ = ConnectionState::Closed;
        }
        changed_.notify_all();
    }

    bool ClientConnection::isOpen() const noexcept
    {
        // A fork child must not lock: a thread that does not exist there may hold the mutex.
        if (forkGeneration_ != currentForkGeneration())
        {
            return false;
        }
        const thread::LocalMutexGuard lock{mutex_};
        return state_ == ConnectionState::Open;
    }

    ClientStats ClientConnection::stats() const noexcept
    {
        ClientStats result{};
        if (forkGeneration_ != currentForkGeneration())
        {
            return result;
        }
        {
            const thread::LocalMutexGuard lock{mutex_};
            // Closed links stay in the table until the next link enters it or the connection closes.
            for (const std::shared_ptr<Link>& link : links_)
            {
                if (!link->closed())
                {
                    ++result.links;
                    if (link->kind() == LinkKind::Callback)
                    {
                        ++result.callbackLinks;
                    }
                }
            }
        }
        result.responderThreads = responderThreads_.load(std::memory_order_acquire);
        result.libraryThreads = libraryThreads_.load(std::memory_order_acquire);
        return result;
    }

    void ClientConnection::setCallbacksReady() noexcept
    {
        // A fork child leaves the parent's shared objects alone.
        if (forkGeneration_ != currentForkGeneration())
        {
            return;
        }
        controlBlock_.header().attach.callbacksReady.store(1U, std::memory_order_release);
    }

    void ClientConnection::postRelease(const ReleaseEntry& entry)
    {
        // A close on another thread ends the wait below, and the owner may drop the connection right after.
        const std::shared_ptr<Connection> pinned = shared_from_this();
        if (forkGeneration_ != currentForkGeneration())
        {
            fail<TransportError>(LastErrorCode::Closed,
                                 "the connection was created before fork; it is not usable in this process");
        }
        ControlBlockHeader& header = controlBlock_.header();
        thread::SharedWaitWordRef& space = controlBlock_.releaseSpace();
        std::uint32_t head = 0U;
        std::uint32_t tail = 0U;
        bool corrupt = false;
        {
            const thread::LocalMutexGuard post{postMutex_};
            for (;;)
            {
                // Eventcount: loaded before the state and the head, so a close or a consumption that the checks
                // below miss changes it and ends the wait.
                const std::uint32_t seen = space.value().load(std::memory_order_acquire);
                if (state() != ConnectionState::Open)
                {
                    fail<TransportError>(LastErrorCode::Closed, "connection " + std::to_string(connectionId()) +
                                                                    " is closed; it takes no release");
                }
                head = header.releaseHead.value.load(std::memory_order_acquire);
                tail = releaseTail_;
                corrupt = (tail - head) > ReleaseCapacity;
                if (corrupt)
                {
                    break;
                }
                if ((tail - head) < ReleaseCapacity)
                {
                    // N reads the entry after its acquire load of the tail.
                    controlBlock_.releaseEntry(tail % ReleaseCapacity) = entry;
                    releaseTail_ = tail + 1U;
                    header.releaseTail.value.store(releaseTail_, std::memory_order_release);
                    break;
                }
                if (space.wait(seen) == thread::WaitResult::Failed)
                {
                    fail<RpcError>(LastErrorCode::OsError, "waiting for room in the release ring of connection " +
                                                               std::to_string(connectionId()) + " failed");
                }
            }
        }
        if (corrupt)
        {
            // Outside the post mutex: close() joins threads.
            close();
            fail<TransportError>(LastErrorCode::ProtocolMismatch,
                                 "the server moved the release ring head of connection " +
                                     std::to_string(connectionId()) + " to " + std::to_string(head) +
                                     ", out of range of this client's tail " + std::to_string(tail) +
                                     "; the connection is closed");
        }
        // A failed ring leaves the entry to N's next wake.
        static_cast<void>(ringDoorbell(controlBlock_.serverDoorbell()));
    }

    void ClientConnection::setContext(void* const context) noexcept
    {
        context_.store(context, std::memory_order_release);
    }

    void* ClientConnection::context() const noexcept
    {
        return context_.load(std::memory_order_acquire);
    }

    ClientHandler* ClientConnection::handler() const noexcept
    {
        return handler_.get();
    }

    void ClientConnection::dispatch(IncomingRequest& request)
    {
        if (handler_ == nullptr)
        {
            throw DispatchFailure{FailureCode::Exception, "the client has no handler for requests"};
        }
        handler_->dispatch(request);
    }

    ConnectionInfo ClientConnection::info() const noexcept
    {
        return ConnectionInfo{connectionId(), serial_, server_, context()};
    }

    std::uint32_t ClientConnection::dispatchConnectionId() const noexcept
    {
        return 0U;
    }

    void ClientConnection::countFailedDispatch() noexcept {}

    std::shared_ptr<Link> ClientConnection::openThreadLink()
    {
        const Clock::time_point deadline = Clock::now() + settings_.handshakeTimeout;
        const Reservation reserved = reserveRequest(LinkKind::Call);
        LinkRequestSlot& slot = controlBlock_.requestSlot(LinkKind::Call, reserved.index);
        // N reads the payload once it claimed the request.
        const LinkRequestPayload payload{static_cast<std::uint32_t>(LinkKind::Call), 0U, 0U};
        std::memcpy(&slot.payload, &payload, sizeof(payload));
        slot.state.store(requestSlotWord(reserved.sequence, RequestState::Requested), std::memory_order_release);
        // A failed ring leaves the request to N's next wake; this thread gives up at its deadline at the latest.
        static_cast<void>(ringDoorbell(controlBlock_.serverDoorbell()));
        awaitOutcome(LinkKind::Call, reserved, deadline, nullptr);
        const TestHooks::BeforeCallLinkOpened hook = TestHooks::beforeCallLinkOpened.load(std::memory_order_acquire);
        if (hook != nullptr)
        {
            hook();
        }

        // N wrote the serial before its exchange to Done. Until this thread attaches, S_T waits for the first
        // message only until its own handshake deadline, so a failure here leaves nothing behind.
        const std::uint32_t linkSerial = slot.outcome.linkSerial;
        std::shared_ptr<Link> link;
        try
        {
            link = Link::open(controlBlock_, LinkKind::Call, linkSerial, reserved.index, settings_.access);
            link->attach();
        }
        catch (...)
        {
            // N frees the slot before it destroys an unattached link: a slot no longer Done means a stop or close
            // ended S_T.
            if (slot.state.load(std::memory_order_acquire) != requestSlotWord(reserved.sequence, RequestState::Done))
            {
                fail<TransportError>(LastErrorCode::Closed,
                                     "the server closed call link " + std::to_string(linkSerial) + " of connection " +
                                         std::to_string(connectionId()) + " before this thread attached it");
            }
            throw;
        }
        bool added = false;
        try
        {
            added = addLink(link);
        }
        catch (...)
        {
            // S_T waits without a deadline once the link is attached.
            link->closeLocal();
            throw;
        }
        if (!added)
        {
            link->closeLocal();
            fail<TransportError>(LastErrorCode::Closed, "connection " + std::to_string(connectionId()) +
                                                            " closed while this thread created its call link");
        }
        return link;
    }

    void ClientConnection::runWatcher(std::promise<void>& ready) noexcept
    {
        // The token is taken and destroyed on M (Windows mutex ownership), before the attach lets N watch it.
        ForkGuardedToken token{};
        os::PeerWatch peer{};
        try
        {
            token = ForkGuardedToken{controlBlock_.memory(), ClientTokenRole, settings_.access};
            peer = os::PeerWatch{controlBlock_.memory(), ServerTokenRole, processIdentityOf(server_)};
        }
        catch (...)
        {
            reportStartFailure(ready);
            token.reset();
            stopRelay();
            return;
        }
        reportStarted(ready);
        if (watchServer(peer))
        {
            // close() stopped M: callback links that nobody serves any more are refused.
            if (sweepRequests(LinkKind::Callback, requestStateBit(RequestState::Requested), RequestState::Rejected,
                              LinkRejectReason::Closing) != 0U)
            {
                static_cast<void>(ringDoorbell(controlBlock_.serverDoorbell()));
            }
        }
        else
        {
            breakConnection();
        }
        peer = os::PeerWatch{};
        token.reset();
        stopRelay();
    }

    bool ClientConnection::watchServer(os::PeerWatch& peer) noexcept
    {
        thread::SharedWaitWordRef& doorbell = controlBlock_.clientDoorbell();
        for (;;)
        {
            const std::uint32_t seen = doorbell.value().load(std::memory_order_acquire);
            // Relay: an initiator that reads the generation after this bump sees every outcome rung up to
            // `seen`, and an outcome rung later ends the wait below, so the next pass bumps again. A bump before the
            // load would miss an outcome rung between the bump and the load.
            notifyRelay();
            if (stopWatcher_.load(std::memory_order_acquire))
            {
                return true;
            }
            // Only bit 0 of the doorbell means something.
            if ((seen & DoorbellClosed) != 0U)
            {
                return false;
            }
            // Finished callback threads ring this doorbell, and so do the server's callback-link requests.
            reapCallbackResponders();
            serveCallbackRequests();
            const thread::PeerWaitResult result =
                thread::waitForDoorbellOrPeer(doorbell, seen, peer, settings_.livenessPeriod);
            if ((result == thread::PeerWaitResult::PeerDied) || (result == thread::PeerWaitResult::Failed))
            {
                // breakConnection() bumps the generation after its sweeps.
                return false;
            }
        }
    }

    void ClientConnection::serveCallbackRequests() noexcept
    {
        const std::uint32_t count = controlBlock_.layout().maxLinksPerDirection;
        for (std::uint32_t index = 0U; index < count; ++index)
        {
            std::atomic<std::uint32_t>& word = controlBlock_.requestSlot(LinkKind::Callback, index).state;
            std::uint32_t observed = word.load(std::memory_order_acquire);
            if (slotState(observed) != static_cast<std::uint32_t>(RequestState::Requested))
            {
                continue;
            }
            const std::uint32_t claimed = requestSlotWord(slotSequence(observed), RequestState::Claimed);
            if (word.compare_exchange_strong(observed, claimed, std::memory_order_acq_rel))
            {
                serveCallbackRequest(index, claimed);
            }
        }
    }

    void ClientConnection::serveCallbackRequest(const std::uint32_t index, const std::uint32_t claimed) noexcept
    {
        const std::uint32_t sequence = slotSequence(claimed);
        // A copy is validated, never the shared payload.
        LinkRequestPayload payload{};
        std::memcpy(&payload, &controlBlock_.requestSlot(LinkKind::Callback, index).payload, sizeof(payload));
        if ((payload.kind != static_cast<std::uint32_t>(LinkKind::Callback)) || (payload.linkSerial == 0U))
        {
            rejectCallbackRequest(controlBlock_, index, sequence, LinkRejectReason::InvalidRequest);
            return;
        }
        // A close running now joins M before it takes the records, so every callback thread M starts is joined; this
        // check only spares a start that would be refused anyway.
        bool open = false;
        try
        {
            const thread::LocalMutexGuard lock{mutex_};
            open = state_ == ConnectionState::Open;
            if (open)
            {
                // Reserved first, so that keeping the record of a started thread cannot fail.
                callbackResponders_.reserve(callbackResponders_.size() + 1U);
            }
        }
        catch (...)
        {
            rejectCallbackRequest(controlBlock_, index, sequence, LinkRejectReason::ThreadStart);
            return;
        }
        if (!open)
        {
            rejectCallbackRequest(controlBlock_, index, sequence, LinkRejectReason::Closing);
            return;
        }
        const TestHooks::BeforeResponderStart hook = TestHooks::beforeResponderStart.load(std::memory_order_acquire);
        if ((hook != nullptr) && (!hook(LibraryRole::ClientResponder)))
        {
            rejectCallbackRequest(controlBlock_, index, sequence, LinkRejectReason::ThreadStart);
            return;
        }
        // Counted before the thread starts, so the counts include it as soon as it serves its first callback.
        responderThreads_.fetch_add(1U, std::memory_order_acq_rel);
        libraryThreads_.fetch_add(1U, std::memory_order_acq_rel);
        std::shared_ptr<CallbackResponder> record;
        try
        {
            record = std::make_shared<CallbackResponder>(index, sequence, payload.linkSerial);
            const std::shared_ptr<ClientConnection> self =
                std::static_pointer_cast<ClientConnection>(shared_from_this());
            // The thread holds its record, so a close() on it can drop the record while the thread still runs.
            record->thread = LibraryThread{LibraryRole::ClientResponder, serial_, settings_.threadOptions,
                                           [self, record] { self->runCallbackResponder(*record); }};
        }
        catch (...)
        {
            responderThreads_.fetch_sub(1U, std::memory_order_acq_rel);
            libraryThreads_.fetch_sub(1U, std::memory_order_acq_rel);
            rejectCallbackRequest(controlBlock_, index, sequence, LinkRejectReason::ThreadStart);
            return;
        }
        const thread::LocalMutexGuard lock{mutex_};
        if (callbackResponders_.size() < callbackResponders_.capacity())
        {
            callbackResponders_.push_back(std::move(record));
            return;
        }
        // Only a close that runs on M itself takes the records while M runs: the thread is not joined then, and it
        // holds the connection until it ends.
        record->thread.detach();
        responderThreads_.fetch_sub(1U, std::memory_order_acq_rel);
        libraryThreads_.fetch_sub(1U, std::memory_order_acq_rel);
    }

    void ClientConnection::runCallbackResponder(CallbackResponder& record) noexcept
    {
        const std::uint32_t index = record.requestIndex;
        const std::uint32_t sequence = record.requestSequence;
        LinkRejectReason refusal = LinkRejectReason::None;
        std::shared_ptr<Link> link;
        try
        {
            link = Link::open(controlBlock_, LinkKind::Callback, record.linkSerial, index, settings_.access);
            link->attach();
        }
        catch (...)
        {
            // A link that cannot be opened, validated or attached refuses the request.
            refusal = LinkRejectReason::InvalidRequest;
        }
        if (refusal == LinkRejectReason::None)
        {
            bool added = false;
            try
            {
                added = addLink(link);
                refusal = added ? LinkRejectReason::None : LinkRejectReason::Closing;
            }
            catch (...)
            {
                refusal = LinkRejectReason::ThreadStart;
            }
            if (!added)
            {
                // The server thread waits without a deadline once the link is attached.
                link->closeLocal();
            }
        }
        if (refusal != LinkRejectReason::None)
        {
            rejectCallbackRequest(controlBlock_, index, sequence, refusal);
        }
        else
        {
            std::uint32_t expected = requestSlotWord(sequence, RequestState::Claimed);
            if (controlBlock_.requestSlot(LinkKind::Callback, index)
                    .state.compare_exchange_strong(expected, requestSlotWord(sequence, RequestState::Done),
                                                   std::memory_order_acq_rel))
            {
                static_cast<void>(ringDoorbell(controlBlock_.serverDoorbell()));
                // The server thread attached nothing: it created the link, so there is no first-message deadline.
                serveLink(*this, link, Clock::time_point::max());
                // A handler that forked returns here in the child too, which must leave the parent's mutex and
                // doorbell alone.
                if (forkGeneration_ != currentForkGeneration())
                {
                    return;
                }
            }
            else
            {
                // The server gave the request up while its connection closed.
                link->closeLocal();
            }
            removeLink(*link);
        }
        // M joins the thread once it sees the flag; the record is not used after it.
        record.finished.store(true, std::memory_order_release);
        static_cast<void>(ringDoorbell(controlBlock_.clientDoorbell()));
    }

    void ClientConnection::reapCallbackResponders() noexcept
    {
        std::vector<std::shared_ptr<CallbackResponder>> finished;
        {
            const thread::LocalMutexGuard lock{mutex_};
            const auto isFinished = [](const std::shared_ptr<CallbackResponder>& record)
            { return record->finished.load(std::memory_order_acquire); };
            if (std::none_of(callbackResponders_.begin(), callbackResponders_.end(), isFinished))
            {
                return;
            }
            try
            {
                finished.reserve(callbackResponders_.size());
            }
            catch (...)
            {
                // Retried at the next wake.
                return;
            }
            // One read of each flag decides where its record goes.
            auto kept = callbackResponders_.begin();
            for (auto record = callbackResponders_.begin(); record != callbackResponders_.end(); ++record)
            {
                if (isFinished(*record))
                {
                    finished.push_back(std::move(*record));
                }
                else
                {
                    if (kept != record)
                    {
                        *kept = std::move(*record);
                    }
                    ++kept;
                }
            }
            callbackResponders_.erase(kept, callbackResponders_.end());
        }
        // Outside the mutex; each thread is on its way out.
        for (const std::shared_ptr<CallbackResponder>& record : finished)
        {
            try
            {
                record->thread.join();
            }
            catch (...)
            {
                record->thread.detach();
            }
            // Nothing serves the link any more, so its request slot may carry the next request.
            std::uint32_t done = requestSlotWord(record->requestSequence, RequestState::Done);
            static_cast<void>(
                controlBlock_.requestSlot(LinkKind::Callback, record->requestIndex)
                    .state.compare_exchange_strong(done, requestSlotWord(record->requestSequence, RequestState::Free),
                                                   std::memory_order_acq_rel));
            responderThreads_.fetch_sub(1U, std::memory_order_acq_rel);
            libraryThreads_.fetch_sub(1U, std::memory_order_acq_rel);
        }
        // The server drops its side of the closed links.
        static_cast<void>(ringDoorbell(controlBlock_.serverDoorbell()));
    }

    void ClientConnection::joinCallbackResponders() noexcept
    {
        std::vector<std::shared_ptr<CallbackResponder>> responders;
        {
            const thread::LocalMutexGuard lock{mutex_};
            responders.swap(callbackResponders_);
        }
        for (const std::shared_ptr<CallbackResponder>& record : responders)
        {
            if (record->thread.isCurrentThread())
            {
                // A callback thread that closes its own connection goes on with its handler and ends on its own,
                // holding its record and the connection until then.
                record->thread.detach();
            }
            else
            {
                try
                {
                    record->thread.join();
                }
                catch (...)
                {
                    record->thread.detach();
                }
            }
            responderThreads_.fetch_sub(1U, std::memory_order_acq_rel);
            libraryThreads_.fetch_sub(1U, std::memory_order_acq_rel);
        }
    }

    void ClientConnection::breakConnection() noexcept
    {
        {
            const thread::LocalMutexGuard lock{mutex_};
            // A close already running keeps its state.
            if (state_ == ConnectionState::Open)
            {
                state_ = ConnectionState::Broken;
            }
            // Blocked calls fail; waking is allowed under the mutex. No link enters the table any more.
            closeLinks(links_);
        }
        changed_.notify_all();
        static_cast<void>(sweepRequests(
            LinkKind::Call, requestStateBit(RequestState::Requested) | requestStateBit(RequestState::Claimed),
            RequestState::Abandoned, LinkRejectReason::None));
        if (sweepRequests(LinkKind::Callback, requestStateBit(RequestState::Requested), RequestState::Rejected,
                          LinkRejectReason::Closing) != 0U)
        {
            static_cast<void>(ringDoorbell(controlBlock_.serverDoorbell()));
        }
        notifyRelay();
        wakeReleasePoster(controlBlock_);
    }

    void ClientConnection::stopWatcher() noexcept
    {
        stopWatcher_.store(true, std::memory_order_release);
        static_cast<void>(ringDoorbell(controlBlock_.clientDoorbell()));
        // Also when M already ended on its own (Broken).
        if (watcher_.joinable() && (!watcher_.isCurrentThread()))
        {
            try
            {
                watcher_.join();
            }
            catch (...)
            {
                watcher_.detach();
            }
            libraryThreads_.fetch_sub(1U, std::memory_order_acq_rel);
        }
    }

    bool ClientConnection::onOwnThread() const noexcept
    {
        const ThreadState* const state = threadStateIfAny();
        return (state != nullptr) && (state->libraryOwnerSerial == serial_) &&
               ((state->libraryRole == LibraryRole::ClientWatcher) ||
                (state->libraryRole == LibraryRole::ClientResponder));
    }

    // ---------------------------------------------------------------------------------------------------------------
    // Detail API

    std::shared_ptr<ClientConnection> connect(const char* const endpoint, const ConnectSettings& settings,
                                              std::shared_ptr<ClientHandler> handler)
    {
        try
        {
            validateEndpoint(endpoint);
            validateConnectSettings(settings);
            const Clock::time_point deadline = Clock::now() + settings.handshakeTimeout;
            const AcceptedConnect accepted = requestConnection(endpoint, settings, deadline);
            // Step 9. A validation failure abandons the attach before it throws.
            ControlBlock block = ControlBlock::open(endpoint, accepted.nonce, accepted.connectionId, settings.access);
            const ProcessRecord server = block.header().fields.server;
            std::shared_ptr<ClientConnection> connection;
            try
            {
                connection = std::make_shared<ClientConnection>(nextConnectionSerial(), std::move(block), settings,
                                                                std::move(handler), server);
            }
            catch (...)
            {
                // A block already taken over is unmapped by now; N then gives up at its attach deadline.
                if (block.memory().valid())
                {
                    abandonPendingAttach(block);
                }
                throw;
            }
            try
            {
                connection->startWatcher();
                connection->attach();
            }
            catch (...)
            {
                connection->abandonAttach();
                connection->close();
                throw;
            }
            return connection;
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    void setClientContext(ClientConnection& connection, void* const context) noexcept
    {
        connection.setContext(context);
    }

    void closeConnection(ClientConnection& connection) noexcept
    {
        connection.close();
    }

    bool isOpen(const ClientConnection& connection) noexcept
    {
        return connection.isOpen();
    }

    ClientStats clientStats(const ClientConnection& connection) noexcept
    {
        return connection.stats();
    }

    Connection& asConnection(ClientConnection& connection) noexcept
    {
        return connection;
    }

    void setCallbacksReady(ClientConnection& connection) noexcept
    {
        connection.setCallbacksReady();
    }

    void postRelease(ClientConnection& connection, const ReleaseEntry& entry)
    {
        try
        {
            connection.postRelease(entry);
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
