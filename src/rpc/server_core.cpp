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
#include <mpcabi/rpc/detail/names.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/test_hooks.hpp>
#include <mpcabi/rpc/detail/thread_state.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/thread/peer_wait.hpp>
#include <mpcabi/thread/wait_word.hpp>
#include <optional>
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

        /// Rings the listener's doorbell, an eventcount the accept thread sleeps on. A failed wake breaks the handle
        /// they share: the accept thread stops the server at its next wake.
        void ringListener(ListenerOwner& listener) noexcept
        {
            thread::SharedWaitWordRef& doorbell = listener.doorbell();
            doorbell.value().fetch_add(1U, std::memory_order_acq_rel);
            static_cast<void>(doorbell.wakeOne());
        }
    } // namespace

    // ---------------------------------------------------------------------------------------------------------------
    // ServerShared

    ServerShared::ServerShared(const char* const serverEndpoint, const ServerSettings& serverSettings,
                               std::shared_ptr<ServerHandler> serverHandler, const std::uint64_t serial)
        : securityDescriptor{(serverSettings.access.windowsSecurityDescriptor != nullptr)
                                 ? serverSettings.access.windowsSecurityDescriptor
                                 : ""},
          settings{serverSettings}, layout{ControlBlockLayout::compute(serverSettings)}, endpoint{},
          handler{std::move(serverHandler)}, coreSerial{serial}, nonce{0U}, stopping{false}, nextConnectionId{1U},
          nextLinkSerial{1U}, connections{0U}, callLinks{0U}, responderThreads{0U}, peakResponderThreads{0U},
          acceptedConnections{0U}, rejectedConnections{0U}, rejectedLinks{0U}, brokenLinks{0U}, failedDispatches{0U},
          failed{false}, failureCode{LastErrorCode::None}, failureMessage{}
    {
        // The caller's string may go before the server does.
        if (serverSettings.access.windowsSecurityDescriptor != nullptr)
        {
            settings.access.windowsSecurityDescriptor = securityDescriptor.c_str();
        }
        static_cast<void>(endpoint.append(serverEndpoint));
    }

    // ---------------------------------------------------------------------------------------------------------------
    // ServerConnection and its watcher N

    struct ServerConnection::Responder final
    {
        Responder(std::shared_ptr<Link> servedLink, const std::uint32_t sequence) noexcept
            : link{std::move(servedLink)}, requestSequence{sequence}, finished{false}, thread{}
        {
        }

        /// The call link S_T serves; it was created for request slot link->requestIndex().
        std::shared_ptr<Link> link;

        /// Sequence of that slot's word while it holds Done for this link.
        std::uint32_t requestSequence;

        /// Set by S_T as its last use of the record; N then joins it.
        std::atomic<bool> finished;

        LibraryThread thread;
    };

    ServerConnection::ServerConnection(const std::uint64_t serial, ControlBlock&& controlBlock,
                                       std::shared_ptr<ServerShared> shared, std::weak_ptr<ServerCore> core,
                                       std::shared_ptr<void> context, const ConnectionInfo& info)
        : Connection{serial, std::move(controlBlock)}, shared_{std::move(shared)}, core_{std::move(core)},
          context_{std::move(context)}, info_{info}, abandoned_{false}, finished_{false}, releaseHead_{0U},
          responders_{}, watcher_{}
    {
        info_.context = context_.get();
    }

    ServerConnection::~ServerConnection() noexcept = default;

    bool ServerConnection::startWatcher()
    {
        const auto ready = std::make_shared<std::promise<void>>();
        std::future<void> started = ready->get_future();
        const std::shared_ptr<ServerConnection> self = std::static_pointer_cast<ServerConnection>(shared_from_this());
        watcher_ = LibraryThread{LibraryRole::ServerWatcher, shared_->coreSerial, shared_->settings.threadOptions,
                                 [self, ready] { self->runWatcher(*ready); }};
        try
        {
            started.get();
        }
        catch (...)
        {
            // N could not take its token and ended right after reporting it.
            joinWatcher();
            return false;
        }
        return true;
    }

    void ServerConnection::abandon() noexcept
    {
        {
            const thread::LocalMutexGuard lock{mutex_};
            abandoned_ = true;
        }
        ring();
    }

    void ServerConnection::ring() noexcept
    {
        // A failed wake breaks the handle N sleeps on: N closes the connection at its next wake.
        static_cast<void>(ringDoorbell(controlBlock_.serverDoorbell()));
    }

    bool ServerConnection::finished() const noexcept
    {
        return finished_.load(std::memory_order_acquire);
    }

    void ServerConnection::joinWatcher() noexcept
    {
        try
        {
            watcher_.join();
        }
        catch (...)
        {
            watcher_.detach();
        }
    }

    const std::shared_ptr<void>& ServerConnection::context() const noexcept
    {
        return context_;
    }

    void ServerConnection::dispatch(IncomingRequest& request)
    {
        shared_->handler->dispatch(request);
    }

    ConnectionInfo ServerConnection::info() const noexcept
    {
        // N wrote the client's record before it served the first link request, and never writes info_ again.
        return info_;
    }

    std::uint32_t ServerConnection::dispatchConnectionId() const noexcept
    {
        return connectionId();
    }

    void ServerConnection::countFailedDispatch() noexcept
    {
        shared_->failedDispatches.fetch_add(1U, std::memory_order_relaxed);
    }

    std::shared_ptr<Link> ServerConnection::openThreadLink()
    {
        // The client's flag only ever goes from 0 to 1.
        if (controlBlock_.header().attach.callbacksReady.load(std::memory_order_acquire) == 0U)
        {
            fail<RpcError>(LastErrorCode::RuntimeError, "the client registered no callbacks");
        }
        const Clock::time_point deadline = Clock::now() + shared_->settings.handshakeTimeout;
        const Reservation reserved = reserveRequest(LinkKind::Callback);
        LinkRequestSlot& slot = controlBlock_.requestSlot(LinkKind::Callback, reserved.index);
        // Until the request is published, nobody but this thread knows the slot; it gives it back on a failure.
        const auto unreserve = [&slot, &reserved]() noexcept
        {
            std::uint32_t expected = requestSlotWord(reserved.sequence, RequestState::Reserved);
            static_cast<void>(slot.state.compare_exchange_strong(
                expected, requestSlotWord(reserved.sequence, RequestState::Free), std::memory_order_acq_rel));
        };
        const std::uint32_t linkSerial = takeLinkSerial();
        if (linkSerial == 0U)
        {
            unreserve();
            fail<RpcError>(LastErrorCode::Exhausted, "the server used every link serial of its instance");
        }
        // The link enters the table before the client can open it, so every close path of the connection reaches it.
        std::shared_ptr<Link> link;
        bool added = false;
        try
        {
            link = Link::create(controlBlock_, LinkKind::Callback, linkSerial, reserved.index, shared_->settings.access,
                                &shared_->brokenLinks);
            added = addLink(link);
        }
        catch (...)
        {
            if (link != nullptr)
            {
                static_cast<void>(link->abandon());
            }
            unreserve();
            throw;
        }
        if (!added)
        {
            static_cast<void>(link->abandon());
            unreserve();
            fail<TransportError>(LastErrorCode::Closed, "connection " + std::to_string(connectionId()) +
                                                            " closed while this thread created its callback link");
        }
        // M reads the payload once it claimed the request.
        const LinkRequestPayload payload{static_cast<std::uint32_t>(LinkKind::Callback), linkSerial, 0U};
        std::memcpy(&slot.payload, &payload, sizeof(payload));
        slot.state.store(requestSlotWord(reserved.sequence, RequestState::Requested), std::memory_order_release);
        // A failed ring leaves the request to M's next wake; this thread gives up at its deadline at the latest.
        static_cast<void>(ringDoorbell(controlBlock_.clientDoorbell()));
        try
        {
            awaitOutcome(LinkKind::Callback, reserved, deadline, link.get());
        }
        catch (...)
        {
            // Nobody serves the link: a callback thread that opens it late finds it abandoned, and one that attached
            // it already sees it closed.
            if (!link->abandon())
            {
                link->closeLocal();
            }
            removeLink(*link);
            throw;
        }
        return link;
    }

    std::uint32_t ServerConnection::openCallbackLinks() const noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        std::uint32_t count = 0U;
        for (const std::shared_ptr<Link>& link : links_)
        {
            if ((link->kind() == LinkKind::Callback) && (!link->closed()))
            {
                ++count;
            }
        }
        return count;
    }

    bool ServerConnection::abandoned() const noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        return abandoned_;
    }

    void ServerConnection::runWatcher(std::promise<void>& ready) noexcept
    {
        // Taken on N, which keeps it and destroys it (Windows mutex ownership), before the client can see the
        // connection.
        ForkGuardedToken token{};
        try
        {
            token = ForkGuardedToken{controlBlock_.memory(), ServerTokenRole, shared_->settings.access};
        }
        catch (...)
        {
            reportStartFailure(ready);
            return;
        }
        reportStarted(ready);
        os::PeerWatch peer{};
        bool connected = false;
        if (awaitAttach(peer))
        {
            shared_->handler->onConnect(info_);
            connected = true;
            if (!inForkChild())
            {
                serve(peer);
            }
        }
        // An onConnect or onRelease that forked returns in the child too, where N ends at once.
        if (inForkChild())
        {
            return;
        }
        closeOnWatcher(token, peer, connected);
    }

    bool ServerConnection::awaitAttach(os::PeerWatch& peer) noexcept
    {
        ControlBlockHeader& header = controlBlock_.header();
        thread::SharedWaitWordRef& doorbell = controlBlock_.serverDoorbell();
        const Clock::time_point deadline = Clock::now() + shared_->settings.handshakeTimeout;
        for (;;)
        {
            const std::uint32_t seen = doorbell.value().load(std::memory_order_acquire);
            std::uint32_t attach = header.attach.state.load(std::memory_order_acquire);
            if (attach == AttachAttached)
            {
                break;
            }
            if (attach != AttachPending)
            {
                // The client gave up, or the state is unknown, which counts as Abandoned.
                return false;
            }
            // Only bit 0 of the doorbell means something.
            const bool giveUp = abandoned() || shared_->stopping.load(std::memory_order_acquire) ||
                                ((seen & DoorbellClosed) != 0U) || (Clock::now() >= deadline);
            const bool broken = (!giveUp) && (doorbell.wait(seen, deadline) == thread::WaitResult::Failed);
            if (giveUp || broken)
            {
                if (header.attach.state.compare_exchange_strong(attach, AttachAbandoned, std::memory_order_acq_rel))
                {
                    return false;
                }
                // The client attached first: serve it, unless the doorbell broke.
                if ((attach != AttachAttached) || broken)
                {
                    return false;
                }
                break;
            }
        }
        const ProcessRecord client = header.attach.client;
        try
        {
            peer = os::PeerWatch{controlBlock_.memory(), ClientTokenRole, processIdentityOf(client)};
        }
        catch (...)
        {
            // A token that cannot be watched counts as a dead client.
            return false;
        }
        // Nobody needs the name once the client attached.
        controlBlock_.memory().unlinkName();
        info_.peer = client;
        return true;
    }

    void ServerConnection::serve(os::PeerWatch& peer) noexcept
    {
        thread::SharedWaitWordRef& doorbell = controlBlock_.serverDoorbell();
        bool stopApplied = false;
        for (;;)
        {
            // Eventcount: everything below is checked after this load; requests, finished responder threads, the
            // close bit and a stop all ring the doorbell.
            const std::uint32_t seen = doorbell.value().load(std::memory_order_acquire);
            // Relay of the callback-link outcomes, bumped between the load and the wait for the reason
            // given in ClientConnection::watchServer().
            notifyRelay();
            // Only bit 0 of the doorbell means something.
            if ((seen & DoorbellClosed) != 0U)
            {
                return;
            }
            reapResponders(false);
            // The client's watcher rings after it reaped the callback thread of a closed callback link.
            dropClosedCallbackLinks();
            // The client rings after each release it posts.
            if (!consumeReleases())
            {
                return;
            }
            const bool stopping = shared_->stopping.load(std::memory_order_acquire);
            if (stopping && (!stopApplied))
            {
                applyStopping();
                stopApplied = true;
            }
            serveCallRequests(stopping);
            // A stopping server closes the connection once every responder thread sent its last reply and ended.
            if (stopping && responders_.empty())
            {
                return;
            }
            const thread::PeerWaitResult result =
                thread::waitForDoorbellOrPeer(doorbell, seen, peer, shared_->settings.livenessPeriod);
            if ((result == thread::PeerWaitResult::PeerDied) || (result == thread::PeerWaitResult::Failed))
            {
                // The close path bumps the generation after its sweeps.
                return;
            }
        }
    }

    void ServerConnection::serveCallRequests(const bool stopping) noexcept
    {
        const std::uint32_t count = controlBlock_.layout().maxLinksPerDirection;
        for (std::uint32_t index = 0U; index < count; ++index)
        {
            std::atomic<std::uint32_t>& word = controlBlock_.requestSlot(LinkKind::Call, index).state;
            std::uint32_t observed = word.load(std::memory_order_acquire);
            if (slotState(observed) != static_cast<std::uint32_t>(RequestState::Requested))
            {
                continue;
            }
            const std::uint32_t claimed = requestSlotWord(slotSequence(observed), RequestState::Claimed);
            if (word.compare_exchange_strong(observed, claimed, std::memory_order_acq_rel))
            {
                serveCallRequest(index, claimed, stopping);
            }
        }
    }

    void ServerConnection::serveCallRequest(const std::uint32_t index, const std::uint32_t claimed,
                                            const bool stopping) noexcept
    {
        LinkRequestSlot& slot = controlBlock_.requestSlot(LinkKind::Call, index);
        const std::uint32_t sequence = slotSequence(claimed);
        // Moves the claimed request to `to`, then rings the client, whose watcher relays the outcome to the waiting
        // thread. False when the client abandoned the request first.
        const auto answer = [this, &slot, claimed, sequence](const RequestState to) noexcept
        {
            std::uint32_t expected = claimed;
            const bool answered =
                slot.state.compare_exchange_strong(expected, requestSlotWord(sequence, to), std::memory_order_acq_rel);
            if (!answered)
            {
                freeAbandonedRequest(slot, expected, sequence);
            }
            static_cast<void>(ringDoorbell(controlBlock_.clientDoorbell()));
            return answered;
        };
        const auto reject = [this, &slot, &answer](const LinkRejectReason reason) noexcept
        {
            slot.outcome.rejectReason = static_cast<std::uint32_t>(reason);
            if (answer(RequestState::Rejected))
            {
                shared_->rejectedLinks.fetch_add(1U, std::memory_order_relaxed);
            }
        };

        // A copy is validated, never the shared payload.
        LinkRequestPayload payload{};
        std::memcpy(&payload, &slot.payload, sizeof(payload));
        if (payload.kind != static_cast<std::uint32_t>(LinkKind::Call))
        {
            reject(LinkRejectReason::InvalidRequest);
            return;
        }
        if (stopping)
        {
            reject(LinkRejectReason::Stopping);
            return;
        }
        if (!reserveResponder())
        {
            reject(LinkRejectReason::ResponderLimit);
            return;
        }
        const std::uint32_t linkSerial = takeLinkSerial();
        if (linkSerial == 0U)
        {
            releaseResponder();
            reject(LinkRejectReason::SerialsExhausted);
            return;
        }
        std::unique_ptr<Responder> record;
        try
        {
            record = std::make_unique<Responder>(Link::create(controlBlock_, LinkKind::Call, linkSerial, index,
                                                              shared_->settings.access, &shared_->brokenLinks),
                                                 sequence);
        }
        catch (...)
        {
            releaseResponder();
            reject(LinkRejectReason::ObjectCreation);
            return;
        }
        bool added = false;
        try
        {
            // Reserved first, so that keeping the record of a started thread cannot fail.
            responders_.reserve(responders_.size() + 1U);
            added = addLink(record->link);
        }
        catch (...)
        {
            releaseResponder();
            reject(LinkRejectReason::ThreadStart);
            return;
        }
        if (!added)
        {
            releaseResponder();
            reject(LinkRejectReason::Closing);
            return;
        }
        if (!startResponder(*record))
        {
            removeLink(*record->link);
            releaseResponder();
            reject(LinkRejectReason::ThreadStart);
            return;
        }
        Link& link = *record->link;
        responders_.push_back(std::move(record));
        shared_->callLinks.fetch_add(1U, std::memory_order_acq_rel);
        // Read by the client after it sees Done.
        slot.outcome.linkSerial = linkSerial;
        if (!answer(RequestState::Done))
        {
            // The client gave the request up, at its deadline or in its close: S_T sees the link closed and ends, and
            // is reaped like any other.
            link.closeLocal();
        }
    }

    bool ServerConnection::startResponder(Responder& record) noexcept
    {
        const TestHooks::BeforeResponderStart hook = TestHooks::beforeResponderStart.load(std::memory_order_acquire);
        if ((hook != nullptr) && (!hook(LibraryRole::ServerResponder)))
        {
            return false;
        }
        try
        {
            const std::shared_ptr<ServerConnection> self =
                std::static_pointer_cast<ServerConnection>(shared_from_this());
            const std::shared_ptr<Link> link = record.link;
            std::atomic<bool>* const finished = &record.finished;
            const std::chrono::milliseconds firstMessage = shared_->settings.handshakeTimeout;
            record.thread = LibraryThread{LibraryRole::ServerResponder, shared_->coreSerial,
                                          shared_->settings.threadOptions, [self, link, finished, firstMessage]
                                          {
                                              serveLink(*self, link, Clock::now() + firstMessage);
                                              // A server function that forked returns here in the child too, which
                                              // must leave the parent's doorbell alone.
                                              if (self->forkGeneration() != currentForkGeneration())
                                              {
                                                  return;
                                              }
                                              // N joins the thread once it sees the flag; the record is not used
                                              // after it.
                                              finished->store(true, std::memory_order_release);
                                              self->ring();
                                          }};
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    void ServerConnection::reapResponders(const bool all) noexcept
    {
        auto record = responders_.begin();
        while (record != responders_.end())
        {
            Responder& responder = **record;
            if ((!all) && (!responder.finished.load(std::memory_order_acquire)))
            {
                ++record;
                continue;
            }
            // Outside every mutex. A busy S_T of the close path leaves once its dispatch returned.
            try
            {
                responder.thread.join();
            }
            catch (...)
            {
                responder.thread.detach();
            }
            // Nothing serves the link any more, so its request slot may carry the next request.
            const Link& link = *responder.link;
            std::uint32_t done = requestSlotWord(responder.requestSequence, RequestState::Done);
            static_cast<void>(
                controlBlock_.requestSlot(LinkKind::Call, link.requestIndex())
                    .state.compare_exchange_strong(done, requestSlotWord(responder.requestSequence, RequestState::Free),
                                                   std::memory_order_acq_rel));
            removeLink(link);
            shared_->callLinks.fetch_sub(1U, std::memory_order_acq_rel);
            releaseResponder();
            record = responders_.erase(record);
        }
    }

    void ServerConnection::applyStopping() noexcept
    {
        // Waking is allowed under the mutex.
        const thread::LocalMutexGuard lock{mutex_};
        for (const std::shared_ptr<Link>& link : links_)
        {
            if (link->kind() == LinkKind::Call)
            {
                link->stop();
            }
        }
    }

    void ServerConnection::dropClosedCallbackLinks() noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        links_.erase(std::remove_if(links_.begin(), links_.end(), [](const std::shared_ptr<Link>& link)
                                    { return (link->kind() == LinkKind::Callback) && link->closed(); }),
                     links_.end());
    }

    bool ServerConnection::consumeReleases() noexcept
    {
        ControlBlockHeader& header = controlBlock_.header();
        const std::uint32_t tail = header.releaseTail.value.load(std::memory_order_acquire);
        if ((tail - releaseHead_) > ReleaseCapacity)
        {
            return false;
        }
        if (tail == releaseHead_)
        {
            return true;
        }
        for (; releaseHead_ != tail; ++releaseHead_)
        {
            // The handler gets a copy, never the shared entry.
            const ReleaseEntry entry = controlBlock_.releaseEntry(releaseHead_ % ReleaseCapacity);
            shared_->handler->onRelease(info_, entry);
            if (inForkChild())
            {
                return false;
            }
        }
        header.releaseHead.value.store(releaseHead_, std::memory_order_release);
        thread::SharedWaitWordRef& space = controlBlock_.releaseSpace();
        space.value().fetch_add(1U, std::memory_order_acq_rel);
        // A failed wake leaves a waiting poster to the next one, or to the close of the connection.
        static_cast<void>(space.wakeOne());
        return true;
    }

    bool ServerConnection::reserveResponder() noexcept
    {
        std::uint32_t count = shared_->responderThreads.load(std::memory_order_acquire);
        do
        {
            if (count >= shared_->settings.maxResponderThreads)
            {
                return false;
            }
        } while (!shared_->responderThreads.compare_exchange_weak(count, count + 1U, std::memory_order_acq_rel,
                                                                  std::memory_order_acquire));
        std::uint32_t peak = shared_->peakResponderThreads.load(std::memory_order_acquire);
        while ((peak < (count + 1U)) && (!shared_->peakResponderThreads.compare_exchange_weak(
                                            peak, count + 1U, std::memory_order_acq_rel, std::memory_order_acquire)))
        {
        }
        return true;
    }

    void ServerConnection::releaseResponder() noexcept
    {
        shared_->responderThreads.fetch_sub(1U, std::memory_order_acq_rel);
    }

    std::uint32_t ServerConnection::takeLinkSerial() noexcept
    {
        std::uint32_t serial = shared_->nextLinkSerial.load(std::memory_order_acquire);
        do
        {
            if (serial == 0U)
            {
                return 0U;
            }
            // After the last serial the counter wraps to 0 and stays there: serials are never reused under a nonce.
        } while (!shared_->nextLinkSerial.compare_exchange_weak(serial, serial + 1U, std::memory_order_acq_rel,
                                                                std::memory_order_acquire));
        return serial;
    }

    void ServerConnection::closeOnWatcher(ForkGuardedToken& token, os::PeerWatch& peer, const bool connected) noexcept
    {
        std::vector<std::shared_ptr<Link>> links;
        {
            const thread::LocalMutexGuard lock{mutex_};
            state_ = ConnectionState::Closing;
            links.swap(links_);
        }
        changed_.notify_all();
        // Blocked calls of the client fail, and the responder threads leave once their dispatch returned.
        closeLinks(links);
        // No call link will be created any more, and nobody answers the initiators of callback links.
        shared_->rejectedLinks.fetch_add(sweepRequests(LinkKind::Call, requestStateBit(RequestState::Requested),
                                                       RequestState::Rejected, LinkRejectReason::Closing),
                                         std::memory_order_relaxed);
        static_cast<void>(sweepRequests(
            LinkKind::Callback, requestStateBit(RequestState::Requested) | requestStateBit(RequestState::Claimed),
            RequestState::Abandoned, LinkRejectReason::None));
        notifyRelay();
        // The client's watcher turns the connection Broken.
        static_cast<void>(closeDoorbell(controlBlock_.clientDoorbell()));
        // A server function that never returns keeps N here (documented), and so does one that a server thread runs
        // for a nested request of the client.
        reapResponders(true);
        awaitDispatches();
        if (connected)
        {
            shared_->handler->onDisconnect(info_);
            // In a fork child that onDisconnect made, N ends here.
            if (inForkChild())
            {
                return;
            }
        }
        if (controlBlock_.memory().ownsName())
        {
            // The client never attached.
            controlBlock_.memory().unlinkName();
        }
        peer = os::PeerWatch{};
        token.reset();
        links.clear();
        {
            const thread::LocalMutexGuard lock{mutex_};
            ++relayGeneration_;
            relayStopped_ = true;
            state_ = ConnectionState::Closed;
        }
        changed_.notify_all();
        finished_.store(true, std::memory_order_release);
        // The accept thread holds the core until it joined this thread, so the lock succeeds while N runs.
        if (const std::shared_ptr<ServerCore> core = core_.lock())
        {
            core->watcherFinished();
        }
    }

    // ---------------------------------------------------------------------------------------------------------------
    // ServerCore and its accept thread

    ServerCore::ServerCore(std::shared_ptr<ServerShared> shared)
        : forkGeneration_{currentForkGeneration()}, shared_{std::move(shared)}, listener_{}, mutex_{}, changed_{},
          connections_{}, acceptThread_{}, joinState_{JoinState::Running}, acceptEnded_{false}, failureReported_{false}
    {
    }

    ServerCore::~ServerCore() noexcept = default;

    void ServerCore::start()
    {
        const auto ready = std::make_shared<std::promise<void>>();
        std::future<void> started = ready->get_future();
        const std::shared_ptr<ServerCore> self = shared_from_this();
        acceptThread_ = LibraryThread{LibraryRole::Accept, shared_->coreSerial, shared_->settings.threadOptions,
                                      [self, ready] { self->runAccept(*ready); }};
        try
        {
            started.get();
        }
        catch (...)
        {
            // The accept thread ended right after reporting; nobody else knows the core yet.
            try
            {
                acceptThread_.join();
            }
            catch (...)
            {
                acceptThread_.detach();
            }
            joinState_ = JoinState::Joined;
            throw;
        }
    }

    void ServerCore::requestStop() noexcept
    {
        if (inForkChild() || shared_->stopping.exchange(true, std::memory_order_acq_rel))
        {
            return;
        }
        // Set before start() returned; after teardown the doorbell still exists until the core goes.
        if (listener_ != nullptr)
        {
            ringListener(*listener_);
        }
        const thread::LocalMutexGuard lock{mutex_};
        for (const std::shared_ptr<ServerConnection>& connection : connections_)
        {
            connection->ring();
        }
    }

    void ServerCore::join()
    {
        if (inForkChild())
        {
            fail<TransportError>(LastErrorCode::Closed,
                                 std::string{"the server of endpoint "} + shared_->endpoint.c_str() +
                                     " was started before fork; it is not usable in this process");
        }
        if (onOwnThread())
        {
            fail<RpcError>(LastErrorCode::RuntimeError, "run() called on a thread of this server");
        }
        std::unique_lock<thread::LocalMutex> lock{mutex_};
        while ((joinState_ == JoinState::Running) || (joinState_ == JoinState::Joining))
        {
            if (joinState_ == JoinState::Joining)
            {
                changed_.wait(lock);
                continue;
            }
            joinState_ = JoinState::Joining;
            lock.unlock();
            bool joined = true;
            try
            {
                acceptThread_.join();
            }
            catch (...)
            {
                acceptThread_.detach();
                joined = false;
            }
            lock.lock();
            joinState_ = joined ? JoinState::Joined : JoinState::Detached;
            changed_.notify_all();
        }
        // releaseServer() on one of the server's threads detached the accept thread, which marks its end instead.
        changed_.wait(lock, [this] { return (joinState_ == JoinState::Joined) || acceptEnded_; });
        // The accept thread wrote the failure before it ended; the join or its end mark under the mutex orders that
        // before this read.
        if (shared_->failed && (!failureReported_))
        {
            failureReported_ = true;
            const LastErrorCode code = shared_->failureCode;
            const std::string message = shared_->failureMessage;
            lock.unlock();
            fail<RpcError>(code, message);
        }
    }

    void ServerCore::release(std::shared_ptr<ServerCore>&& core) noexcept
    {
        const std::shared_ptr<ServerCore> held = std::move(core);
        if ((held == nullptr) || held->inForkChild())
        {
            return;
        }
        held->requestStop();
        // Joining on a server thread would wait for that thread or its caller. The accept thread's own reference keeps
        // the core until it returns.
        if (held->onOwnThread())
        {
            const thread::LocalMutexGuard lock{held->mutex_};
            if (held->joinState_ == JoinState::Running)
            {
                held->acceptThread_.detach();
                held->joinState_ = JoinState::Detached;
            }
            return;
        }
        try
        {
            held->join();
        }
        catch (...) // NOLINT(bugprone-empty-catch): the failure stays recorded in the last error of this thread
        {
        }
    }

    ServerStats ServerCore::stats() const noexcept
    {
        ServerStats result{};
        if (inForkChild())
        {
            return result;
        }
        result.connections = shared_->connections.load(std::memory_order_acquire);
        result.callLinks = shared_->callLinks.load(std::memory_order_acquire);
        result.responderThreads = shared_->responderThreads.load(std::memory_order_acquire);
        result.peakResponderThreads = shared_->peakResponderThreads.load(std::memory_order_acquire);
        result.acceptedConnections = shared_->acceptedConnections.load(std::memory_order_relaxed);
        result.rejectedConnections = shared_->rejectedConnections.load(std::memory_order_relaxed);
        result.rejectedLinks = shared_->rejectedLinks.load(std::memory_order_relaxed);
        result.brokenLinks = shared_->brokenLinks.load(std::memory_order_relaxed);
        result.failedDispatches = shared_->failedDispatches.load(std::memory_order_relaxed);
        // Callback links have no server thread whose end could count them down; their tables tell which are open.
        const thread::LocalMutexGuard lock{mutex_};
        for (const std::shared_ptr<ServerConnection>& connection : connections_)
        {
            result.callbackLinks += connection->openCallbackLinks();
        }
        return result;
    }

    std::shared_ptr<void> ServerCore::firstConnectionContext() noexcept
    {
        if (inForkChild())
        {
            return nullptr;
        }
        const thread::LocalMutexGuard lock{mutex_};
        for (const std::shared_ptr<ServerConnection>& connection : connections_)
        {
            if ((!connection->finished()) && (connection->context() != nullptr))
            {
                return connection->context();
            }
        }
        return nullptr;
    }

    std::uint64_t ServerCore::serial() const noexcept
    {
        return shared_->coreSerial;
    }

    void ServerCore::watcherFinished() noexcept
    {
        {
            // N set its finished flag before; taking the mutex orders that before the predicate check of an accept
            // thread waiting on changed_.
            const thread::LocalMutexGuard lock{mutex_};
        }
        changed_.notify_all();
        if (listener_ != nullptr)
        {
            ringListener(*listener_);
        }
    }

    bool ServerCore::onOwnThread() const noexcept
    {
        const ThreadState* const state = threadStateIfAny();
        if ((state == nullptr) || (state->libraryOwnerSerial != shared_->coreSerial))
        {
            return false;
        }
        return (state->libraryRole == LibraryRole::Accept) || (state->libraryRole == LibraryRole::ServerWatcher) ||
               (state->libraryRole == LibraryRole::ServerResponder);
    }

    bool ServerCore::inForkChild() const noexcept
    {
        return forkGeneration_ != currentForkGeneration();
    }

    void ServerCore::runAccept(std::promise<void>& ready) noexcept
    {
        try
        {
            // The owner token is taken on this thread, which keeps it until the teardown.
            listener_ = ListenerOwner::start(shared_->endpoint.c_str(), shared_->settings.access,
                                             shared_->settings.livenessPeriod);
            shared_->nonce = listener_->nonce();
        }
        catch (...)
        {
            reportStartFailure(ready);
            return;
        }
        reportStarted(ready);
        acceptLoop();
        // In a fork child that makeConnectionContext made, a thread that does not exist there may hold the mutex.
        if (!inForkChild())
        {
            markAcceptEnded();
        }
    }

    void ServerCore::markAcceptEnded() noexcept
    {
        {
            const thread::LocalMutexGuard lock{mutex_};
            acceptEnded_ = true;
        }
        // The thread still holds the core here, so a joiner that wakes and drops its own reference frees nothing.
        changed_.notify_all();
    }

    void ServerCore::acceptLoop() noexcept
    {
        thread::SharedWaitWordRef& doorbell = listener_->doorbell();
        bool doorbellBroken = false;
        for (;;)
        {
            // Eventcount: everything below is checked after this load, and every change rings the doorbell.
            const std::uint32_t seen = doorbell.value().load(std::memory_order_acquire);
            reapFinishedWatchers();
            Clock::time_point nextProbe = Clock::time_point::max();
            if (shared_->stopping.load(std::memory_order_acquire))
            {
                shared_->rejectedConnections.fetch_add(listener_->rejectRequested(ConnectRejectReason::Stopping),
                                                       std::memory_order_relaxed);
                if (connections_.empty())
                {
                    listener_->teardown();
                    return;
                }
            }
            else
            {
                const ListenerScan scan = listener_->scan(Clock::now());
                for (std::uint32_t index = 0U; index < ListenerSlotCount; ++index)
                {
                    if ((scan.requested & (std::uint64_t{1U} << index)) != 0U)
                    {
                        serveSlot(index);
                        if (inForkChild())
                        {
                            return;
                        }
                    }
                }
                // Slots of dead claimants come back; the wait is timed only while a slot is held.
                nextProbe = listener_->probeAndReclaim(Clock::now());
            }
            if (doorbellBroken)
            {
                waitForFinishedWatcher();
                continue;
            }
            const thread::WaitResult result =
                (nextProbe == Clock::time_point::max()) ? doorbell.wait(seen) : doorbell.wait(seen, nextProbe);
            if (result == thread::WaitResult::Failed)
            {
                // The doorbell cannot be slept on any more: stop the server, and wait for the connections to close
                // on changed_ instead.
                doorbellBroken = true;
                shared_->failed = true;
                shared_->failureCode = LastErrorCode::OsError;
                try
                {
                    shared_->failureMessage = std::string{"waiting on the listener of endpoint "} +
                                              shared_->endpoint.c_str() + " failed; the server stopped";
                }
                catch (...) // NOLINT(bugprone-empty-catch): the code alone is reported
                {
                }
                requestStop();
            }
        }
    }

    void ServerCore::serveSlot(const std::uint32_t index) noexcept
    {
        ListenerOwner& listener = *listener_;
        const std::uint32_t observed = listener.slot(index).word.value.load(std::memory_order_acquire);
        ListenerRequest request{};
        if (!listener.beginServe(index, observed, request))
        {
            return;
        }
        const auto reject = [this, &listener, index, observed](const ConnectRejectReason reason) noexcept
        {
            if (listener.finishServe(index, observed, reason, 0U))
            {
                shared_->rejectedConnections.fetch_add(1U, std::memory_order_relaxed);
            }
        };
        if (shared_->stopping.load(std::memory_order_acquire))
        {
            reject(ConnectRejectReason::Stopping);
            return;
        }
        if (request.clientStackBound < 64U)
        {
            reject(ConnectRejectReason::InvalidRequest);
            return;
        }
        if (shared_->layout.stackBytes > request.clientStackBound)
        {
            reject(ConnectRejectReason::StackBound);
            return;
        }
        const std::uint32_t connectionId = shared_->nextConnectionId;
        if (connectionId == 0U)
        {
            reject(ConnectRejectReason::ConnectionLimit);
            return;
        }
        // Ids are never reused under one nonce; after the last one the counter stays 0.
        shared_->nextConnectionId = connectionId + 1U;

        const std::uint64_t connectionSerial = nextConnectionSerial();
        const ConnectionInfo info{connectionId, connectionSerial, request.client, nullptr};
        std::shared_ptr<void> context;
        bool refused = false;
        try
        {
            context = shared_->handler->makeConnectionContext(info);
        }
        catch (...)
        {
            refused = true;
        }
        // A handler that forked returns in the child too, where the accept thread ends at once. It runs
        // before the control block exists, whose creating handle would remove the name in the child.
        if (inForkChild())
        {
            return;
        }
        if (refused)
        {
            reject(ConnectRejectReason::HandlerRefused);
            return;
        }
        std::optional<ControlBlock> block;
        try
        {
            block.emplace(ControlBlock::create(shared_->endpoint.c_str(), shared_->nonce, connectionId, shared_->layout,
                                               processRecord(), shared_->settings.access));
        }
        catch (...)
        {
            reject(ConnectRejectReason::ObjectCreation);
            return;
        }

        // The connection is in connections_ before the client can learn about it, so a stop rings it.
        std::shared_ptr<ServerConnection> connection;
        try
        {
            connection = std::make_shared<ServerConnection>(connectionSerial, std::move(*block), shared_,
                                                            weak_from_this(), std::move(context), info);
            const thread::LocalMutexGuard lock{mutex_};
            connections_.push_back(connection);
            shared_->connections.store(static_cast<std::uint32_t>(connections_.size()), std::memory_order_release);
        }
        catch (...)
        {
            reject(ConnectRejectReason::ThreadStart);
            return;
        }
        bool started = false;
        try
        {
            started = connection->startWatcher();
        }
        catch (...)
        {
            started = false;
        }
        if (!started)
        {
            {
                const thread::LocalMutexGuard lock{mutex_};
                connections_.erase(std::remove(connections_.begin(), connections_.end(), connection),
                                   connections_.end());
                shared_->connections.store(static_cast<std::uint32_t>(connections_.size()), std::memory_order_release);
            }
            reject(ConnectRejectReason::ThreadStart);
            return;
        }

        const TestHooks::BeforeAcceptPublished hook = TestHooks::beforeAcceptPublished.load(std::memory_order_acquire);
        if (hook != nullptr)
        {
            hook(connectionId);
        }
        // A stop requested while the connection was being created refuses it like a request still pending at the
        // stop, so the client gets TransportError Closed. A stop after this check reaches N in its attach phase.
        if (shared_->stopping.load(std::memory_order_acquire))
        {
            reject(ConnectRejectReason::Stopping);
            connection->abandon();
            return;
        }
        if (listener.finishServe(index, observed, ConnectRejectReason::None, connectionId))
        {
            shared_->acceptedConnections.fetch_add(1U, std::memory_order_relaxed);
        }
        else
        {
            // The client cancelled first. N closes the connection, which is then reaped like any other.
            connection->abandon();
        }
    }

    void ServerCore::reapFinishedWatchers() noexcept
    {
        // Only this thread changes connections_, so it reads it without the mutex.
        if (std::none_of(connections_.begin(), connections_.end(),
                         [](const std::shared_ptr<ServerConnection>& connection) { return connection->finished(); }))
        {
            return;
        }
        std::vector<std::shared_ptr<ServerConnection>> finished;
        try
        {
            finished.reserve(connections_.size());
        }
        catch (...)
        {
            // Retried at the next wake.
            return;
        }
        {
            const thread::LocalMutexGuard lock{mutex_};
            const auto first = std::stable_partition(connections_.begin(), connections_.end(),
                                                     [](const std::shared_ptr<ServerConnection>& connection)
                                                     { return !connection->finished(); });
            for (auto it = first; it != connections_.end(); ++it)
            {
                finished.push_back(std::move(*it));
            }
            connections_.erase(first, connections_.end());
            shared_->connections.store(static_cast<std::uint32_t>(connections_.size()), std::memory_order_release);
        }
        // Outside the mutex: N may still be on its way out.
        for (const std::shared_ptr<ServerConnection>& connection : finished)
        {
            connection->joinWatcher();
        }
    }

    void ServerCore::waitForFinishedWatcher() noexcept
    {
        std::unique_lock<thread::LocalMutex> lock{mutex_};
        changed_.wait(lock,
                      [this]
                      {
                          return connections_.empty() ||
                                 std::any_of(connections_.begin(), connections_.end(),
                                             [](const std::shared_ptr<ServerConnection>& connection)
                                             { return connection->finished(); });
                      });
    }

    // ---------------------------------------------------------------------------------------------------------------
    // Detail API

    std::shared_ptr<ServerCore> startServer(const char* const endpoint, const ServerSettings& settings,
                                            std::shared_ptr<ServerHandler> handler)
    {
        try
        {
            validateEndpoint(endpoint);
            validateServerSettings(settings);
            if (handler == nullptr)
            {
                fail<RpcError>(LastErrorCode::InvalidArgument, "startServer needs a ServerHandler");
            }
            auto shared =
                std::make_shared<ServerShared>(endpoint, settings, std::move(handler), nextConnectionSerial());
            auto core = std::make_shared<ServerCore>(std::move(shared));
            core->start();
            return core;
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    void requestServerStop(ServerCore& server) noexcept
    {
        server.requestStop();
    }

    void joinServer(ServerCore& server)
    {
        try
        {
            server.join();
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    void releaseServer(std::shared_ptr<ServerCore>&& server) noexcept
    {
        ServerCore::release(std::move(server));
    }

    ServerStats serverStats(const ServerCore& server) noexcept
    {
        return server.stats();
    }

    std::shared_ptr<void> firstConnectionContext(ServerCore& server) noexcept
    {
        return server.firstConnectionContext();
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
