// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/rpc/detail/connection.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/link.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mutex>
#include <string>
#include <utility>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        using mpcabi::detail::LastErrorCode;
        using Clock = std::chrono::steady_clock;

        /// Bit of Connection::dispatches_ that makes beginDispatch() refuse.
        constexpr std::uint32_t DispatchesClosed = 0x80000000U;

        const char* linkKindName(const LinkKind kind) noexcept
        {
            return (kind == LinkKind::Call) ? "call link" : "callback link";
        }

        /// Throws the exception for a link request that the responder side rejected with `reason`.
        [[noreturn]] void failRejected(const LinkKind kind, const std::uint32_t reason, const ObjectName& endpoint)
        {
            const std::string link = linkKindName(kind);
            switch (static_cast<LinkRejectReason>(reason))
            {
            case LinkRejectReason::Stopping:
                fail<TransportError>(LastErrorCode::Closed,
                                     std::string{"the server of endpoint "} + endpoint.c_str() + " is stopping");
            case LinkRejectReason::ResponderLimit:
                fail<RpcError>(LastErrorCode::Exhausted, "the server refused a " + link +
                                                             ": its responder thread limit is reached "
                                                             "(ServerOptions::maxResponderThreads)");
            case LinkRejectReason::ThreadStart:
                fail<RpcError>(LastErrorCode::Exhausted, "the peer could not start the responder thread of a " + link);
            case LinkRejectReason::ObjectCreation:
                fail<RpcError>(LastErrorCode::OsError, "the server could not create a " + link);
            case LinkRejectReason::InvalidRequest:
                fail<TransportError>(LastErrorCode::ProtocolMismatch,
                                     "the peer refused a " + link + " request as invalid");
            case LinkRejectReason::CallbacksNotReady:
                fail<RpcError>(LastErrorCode::RuntimeError, "the client registered no callbacks");
            case LinkRejectReason::Closing:
                fail<TransportError>(LastErrorCode::Closed, "the peer closed the connection");
            case LinkRejectReason::SerialsExhausted:
                fail<RpcError>(LastErrorCode::Exhausted, "the server used every link serial of its instance");
            case LinkRejectReason::None:
            default:
                fail<TransportError>(LastErrorCode::ProtocolMismatch, "the peer rejected a " + link +
                                                                          " request for the unknown reason " +
                                                                          std::to_string(reason));
            }
        }

        /// Throws TransportError Timeout for a link request of `kind` that its initiator gave up at its deadline.
        [[noreturn]] void failLinkTimeout(const LinkKind kind, const ObjectName& endpoint)
        {
            fail<TransportError>(LastErrorCode::Timeout,
                                 std::string{"the peer did not set up a "} + linkKindName(kind) + " of endpoint " +
                                     endpoint.c_str() + " within the handshake timeout (" +
                                     ((kind == LinkKind::Call) ? "ConnectOptions" : "ServerOptions") +
                                     "::handshakeTimeout)");
        }
    } // namespace

    Connection::Connection(const std::uint64_t serial, ControlBlock&& controlBlock)
        : serial_{serial}, forkGeneration_{currentForkGeneration()}, controlBlock_{std::move(controlBlock)},
          dispatches_{0U}, mutex_{}, changed_{}, state_{ConnectionState::Open}, relayGeneration_{0U},
          relayStopped_{false}, links_{}
    {
    }

    Connection::~Connection() noexcept = default;

    std::uint64_t Connection::serial() const noexcept
    {
        return serial_;
    }

    std::uint32_t Connection::connectionId() const noexcept
    {
        return controlBlock_.connectionId();
    }

    std::uint64_t Connection::nonce() const noexcept
    {
        return controlBlock_.nonce();
    }

    std::size_t Connection::stackBytes() const noexcept
    {
        return controlBlock_.layout().stackBytes;
    }

    std::uint64_t Connection::forkGeneration() const noexcept
    {
        return forkGeneration_;
    }

    bool Connection::inForkChild() const noexcept
    {
        return forkGeneration_ != currentForkGeneration();
    }

    ControlBlock& Connection::controlBlock() noexcept
    {
        return controlBlock_;
    }

    const ObjectName& Connection::endpoint() const noexcept
    {
        return controlBlock_.endpoint();
    }

    ConnectionState Connection::state() const noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        return state_;
    }

    bool Connection::addLink(std::shared_ptr<Link> link)
    {
        const thread::LocalMutexGuard lock{mutex_};
        if (state_ != ConnectionState::Open)
        {
            return false;
        }
        links_.erase(std::remove_if(links_.begin(), links_.end(),
                                    [](const std::shared_ptr<Link>& item) { return item->closed(); }),
                     links_.end());
        links_.push_back(std::move(link));
        return true;
    }

    void Connection::removeLink(const Link& link) noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        links_.erase(std::remove_if(links_.begin(), links_.end(),
                                    [&link](const std::shared_ptr<Link>& item) { return item.get() == &link; }),
                     links_.end());
    }

    bool Connection::beginDispatch() noexcept
    {
        if ((dispatches_.fetch_add(1U, std::memory_order_acq_rel) & DispatchesClosed) == 0U)
        {
            return true;
        }
        endDispatch();
        return false;
    }

    void Connection::endDispatch() noexcept
    {
        if (dispatches_.fetch_sub(1U, std::memory_order_acq_rel) == (DispatchesClosed | 1U))
        {
            // awaitDispatches() checks the count under the mutex, so it is waiting or sees the count already.
            {
                const thread::LocalMutexGuard lock{mutex_};
            }
            changed_.notify_all();
        }
    }

    void Connection::awaitDispatches() noexcept
    {
        if (dispatches_.fetch_or(DispatchesClosed, std::memory_order_acq_rel) == 0U)
        {
            return;
        }
        std::unique_lock<thread::LocalMutex> lock{mutex_};
        changed_.wait(lock, [this] { return dispatches_.load(std::memory_order_acquire) == DispatchesClosed; });
    }

    void Connection::notifyRelay() noexcept
    {
        {
            const thread::LocalMutexGuard lock{mutex_};
            ++relayGeneration_;
        }
        changed_.notify_all();
    }

    RelayView Connection::relayView() const noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        return RelayView{relayGeneration_, (state_ == ConnectionState::Open) && (!relayStopped_)};
    }

    RelayView Connection::waitForRelay(const std::uint64_t seen,
                                       const std::chrono::steady_clock::time_point deadline) noexcept
    {
        std::unique_lock<thread::LocalMutex> lock{mutex_};
        const auto moved = [this, seen]
        { return (relayGeneration_ != seen) || (state_ != ConnectionState::Open) || relayStopped_; };
        if (deadline == std::chrono::steady_clock::time_point::max())
        {
            // Untimed: some standard libraries overflow converting time_point::max() in wait_until (GCC bug 58931).
            changed_.wait(lock, moved);
        }
        else
        {
            static_cast<void>(changed_.wait_until(lock, deadline, moved));
        }
        return RelayView{relayGeneration_, (state_ == ConnectionState::Open) && (!relayStopped_)};
    }

    Connection::Reservation Connection::reserveRequest(const LinkKind kind)
    {
        const thread::LocalMutexGuard lock{mutex_};
        // Under the mutex: a close sets Closing under it before it sweeps, so every reservation it misses fails here.
        if (state_ != ConnectionState::Open)
        {
            fail<TransportError>(LastErrorCode::Closed,
                                 "connection " + std::to_string(connectionId()) + " is closed; no link can start");
        }
        const std::uint32_t count = controlBlock_.layout().maxLinksPerDirection;
        for (std::uint32_t index = 0U; index < count; ++index)
        {
            std::atomic<std::uint32_t>& word = controlBlock_.requestSlot(kind, index).state;
            std::uint32_t observed = word.load(std::memory_order_acquire);
            if (slotState(observed) != static_cast<std::uint32_t>(RequestState::Free))
            {
                continue;
            }
            const std::uint32_t sequence = nextSlotSequence(slotSequence(observed));
            if (word.compare_exchange_strong(observed, requestSlotWord(sequence, RequestState::Reserved),
                                             std::memory_order_acq_rel))
            {
                return Reservation{index, sequence};
            }
        }
        fail<RpcError>(LastErrorCode::Exhausted, "link limit reached: maxLinksPerConnection = " +
                                                     std::to_string(count) + " (ServerOptions::maxLinksPerConnection)");
    }

    void Connection::awaitOutcome(const LinkKind kind, const Reservation& reserved,
                                  std::chrono::steady_clock::time_point deadline, Link* const created)
    {
        LinkRequestSlot& slot = controlBlock_.requestSlot(kind, reserved.index);
        const std::uint32_t requested = requestSlotWord(reserved.sequence, RequestState::Requested);
        const std::uint32_t abandoned = requestSlotWord(reserved.sequence, RequestState::Abandoned);
        const std::uint32_t freed = requestSlotWord(reserved.sequence, RequestState::Free);
        // Once `created` is abandoned, the responder side can only reject the request.
        bool linkAbandoned = false;
        for (;;)
        {
            // The view comes first: an outcome the slot does not show yet is rung later, and the watcher advances
            // the generation after that ring.
            const RelayView view = relayView();
            std::uint32_t observed = slot.state.load(std::memory_order_acquire);
            if (slotSequence(observed) != reserved.sequence)
            {
                fail<TransportError>(LastErrorCode::ProtocolMismatch,
                                     "link request slot " + std::to_string(reserved.index) +
                                         " moved to another request while this thread waited for its outcome");
            }
            switch (static_cast<RequestState>(slotState(observed)))
            {
            case RequestState::Done:
                return;
            case RequestState::Rejected:
            {
                // Written by the responder side before its exchange to Rejected.
                const std::uint32_t reason = slot.outcome.rejectReason;
                if (view.relaying)
                {
                    static_cast<void>(slot.state.compare_exchange_strong(observed, freed, std::memory_order_acq_rel));
                }
                if (linkAbandoned)
                {
                    failLinkTimeout(kind, endpoint());
                }
                failRejected(kind, reason, endpoint());
            }
            case RequestState::Abandoned:
            case RequestState::Free:
                // Only this side's close or death sweep abandons a request this thread still waits for. Free with this
                // sequence: the responder side freed such a request, or a stop or close ended the thread serving the
                // new link and the responder side reaped it before this thread attached the link.
                fail<TransportError>(LastErrorCode::Closed, "connection " + std::to_string(connectionId()) +
                                                                " closed while this thread created its " +
                                                                linkKindName(kind));
            case RequestState::Requested:
            case RequestState::Claimed:
                break;
            case RequestState::Reserved:
            default:
                fail<TransportError>(LastErrorCode::ProtocolMismatch,
                                     "link request slot " + std::to_string(reserved.index) + " holds the state " +
                                         std::to_string(slotState(observed)) + " while its request is pending");
            }
            const bool pending = observed == requested;
            if (!view.relaying)
            {
                // Nobody relays outcomes any more; a claimed request stays with the dying connection.
                if (pending)
                {
                    static_cast<void>(
                        slot.state.compare_exchange_strong(observed, abandoned, std::memory_order_acq_rel));
                }
                fail<TransportError>(LastErrorCode::Closed, "connection " + std::to_string(connectionId()) +
                                                                " closed while this thread created its " +
                                                                linkKindName(kind));
            }
            if (Clock::now() >= deadline)
            {
                if ((created != nullptr) && (!created->abandon()))
                {
                    // The responder side attached the link first, so its outcome follows at once.
                    deadline = Clock::time_point::max();
                    continue;
                }
                linkAbandoned = created != nullptr;
                if (slot.state.compare_exchange_strong(observed, abandoned, std::memory_order_acq_rel))
                {
                    if (pending)
                    {
                        // Nobody claimed the request, so nobody else frees its slot.
                        std::uint32_t given = abandoned;
                        static_cast<void>(slot.state.compare_exchange_strong(given, freed, std::memory_order_acq_rel));
                    }
                    failLinkTimeout(kind, endpoint());
                }
                // Claimed or answered meanwhile.
                continue;
            }
            static_cast<void>(waitForRelay(view.generation, deadline));
        }
    }

    void Connection::closeLinks(const std::vector<std::shared_ptr<Link>>& links) noexcept
    {
        for (const std::shared_ptr<Link>& link : links)
        {
            link->closeLocal();
        }
    }

    void Connection::stopRelay() noexcept
    {
        {
            const thread::LocalMutexGuard lock{mutex_};
            ++relayGeneration_;
            relayStopped_ = true;
        }
        changed_.notify_all();
    }

    std::uint32_t Connection::sweepRequests(const LinkKind kind, const std::uint32_t fromStates, const RequestState to,
                                            const LinkRejectReason reason) noexcept
    {
        std::uint32_t moved = 0U;
        const std::uint32_t count = controlBlock_.layout().maxLinksPerDirection;
        for (std::uint32_t index = 0U; index < count; ++index)
        {
            LinkRequestSlot& slot = controlBlock_.requestSlot(kind, index);
            std::uint32_t observed = slot.state.load(std::memory_order_acquire);
            // A failed CAS reloads the word; the loop ends once the slot holds a state outside the mask.
            while ((slotState(observed) < 32U) && ((fromStates & (1U << slotState(observed))) != 0U))
            {
                if (to == RequestState::Rejected)
                {
                    // Read by the initiator once it sees Rejected; only the responder side rejects.
                    slot.outcome.rejectReason = static_cast<std::uint32_t>(reason);
                }
                if (slot.state.compare_exchange_weak(observed, requestSlotWord(slotSequence(observed), to),
                                                     std::memory_order_acq_rel, std::memory_order_acquire))
                {
                    ++moved;
                    break;
                }
            }
        }
        return moved;
    }

    std::size_t negotiatedStackBytes(const Connection& connection) noexcept
    {
        return connection.stackBytes();
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
