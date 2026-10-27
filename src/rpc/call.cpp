// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/connection.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/link.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/thread_state.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <string>
#include <utility>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Makes leases; the constructor of CallStacksLease is private to it.
    struct CallStacksLeaseAccess final
    {
        static CallStacksLease make(CallStacks* const stacks, const bool owned) noexcept
        {
            return CallStacksLease{stacks, owned};
        }
    };

    namespace
    {
        using mpcabi::detail::LastErrorCode;
        using Clock = std::chrono::steady_clock;

        /// Where a request goes: a link, the end of it this thread holds, and the request's depth on it.
        struct Route final
        {
            std::shared_ptr<Link> link;
            LinkSide side;
            std::uint32_t depth;

            /// The thread's own link (registry), as opposed to the link of a request it dispatches (nested).
            bool own;
        };

        /// Counts a call() frame of the thread for the whole call.
        class ActiveCall final
        {
          public:
            explicit ActiveCall(ThreadState& state) noexcept : state_{state}
            {
                ++state_.activeCalls;
            }

            ~ActiveCall() noexcept
            {
                --state_.activeCalls;
            }

            ActiveCall(const ActiveCall&) = delete;
            ActiveCall& operator=(const ActiveCall&) = delete;

          private:
            ThreadState& state_;
        };

        /// Keeps the dispatch entry of a request on the thread's dispatch stack while its handler runs.
        class DispatchScope final
        {
          public:
            /// Throws std::bad_alloc beyond the reserved depth.
            DispatchScope(ThreadState& state, DispatchEntry&& entry) : state_{state}
            {
                state_.dispatchStack.push_back(std::move(entry));
            }

            ~DispatchScope() noexcept
            {
                state_.dispatchStack.pop_back();
            }

            DispatchScope(const DispatchScope&) = delete;
            DispatchScope& operator=(const DispatchScope&) = delete;

          private:
            ThreadState& state_;
        };

        bool isWatcher(const LibraryRole role) noexcept
        {
            return (role == LibraryRole::Accept) || (role == LibraryRole::ServerWatcher) ||
                   (role == LibraryRole::ClientWatcher);
        }

        bool isRequestKind(const std::uint32_t kind) noexcept
        {
            return (kind == static_cast<std::uint32_t>(MessageKind::FunctionCall)) ||
                   (kind == static_cast<std::uint32_t>(MessageKind::CallbackCall));
        }

        /// Whether the terminated `name` fits a wire field of `bytes` bytes; null is an empty name.
        bool fitsField(const char* const name, const std::size_t bytes) noexcept
        {
            if (name == nullptr)
            {
                return true;
            }
            for (std::size_t index = 0U; index < bytes; ++index)
            {
                if (name[index] == '\0')
                {
                    return true;
                }
            }
            return false;
        }

        [[noreturn]] void failInvalid(const std::string& message)
        {
            fail<RpcError>(LastErrorCode::InvalidArgument, message);
        }

        /// Throws RpcError InvalidArgument when `head` or `arguments` cannot travel on links of `stackBytes`, or when
        /// `reply` cannot take what comes back, so a bad request fails before any link exists for it.
        void validateRequest(const RequestHead& head, const SharedStack& arguments, const CallStacks& reply,
                             const std::size_t stackBytes)
        {
            if ((head.kind != MessageKind::FunctionCall) && (head.kind != MessageKind::CallbackCall))
            {
                failInvalid("RequestHead::kind must be FunctionCall or CallbackCall");
            }
            if (!fitsField(head.functionName, MaxFunctionNameBytes))
            {
                failInvalid("the function name needs more than MPCABI_MAX_FUNCTION_NAME_BYTES = " +
                            std::to_string(MaxFunctionNameBytes) + " bytes");
            }
            if (!fitsField(head.callbackTypeName, MaxCallbackTypeNameBytes))
            {
                failInvalid("the callback type name needs more than MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES = " +
                            std::to_string(MaxCallbackTypeNameBytes) + " bytes");
            }
            if (head.pointerCopyCount > MaxCallbackPointerCopyCount)
            {
                failInvalid("RequestHead::pointerCopyCount is " + std::to_string(head.pointerCopyCount) +
                            "; MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT is " +
                            std::to_string(MaxCallbackPointerCopyCount));
            }
            if ((head.pointerCopyCount != 0U) && (head.pointerCopies == nullptr))
            {
                failInvalid("RequestHead::pointerCopies is null");
            }
            for (std::uint32_t index = 0U; index < head.pointerCopyCount; ++index)
            {
                const WirePointerCopy& copy = head.pointerCopies[index];
                if ((std::uint64_t{copy.stackOffset} + copy.byteCount) > stackBytes)
                {
                    failInvalid("pointer copy " + std::to_string(index) + " lies outside the stack");
                }
            }
            if ((head.flags & ~MessageKnownFlags) != 0U)
            {
                failInvalid("RequestHead::flags holds unknown bits");
            }
            if (arguments.capacity() != stackBytes)
            {
                failInvalid("the argument stack holds " + std::to_string(arguments.capacity()) +
                            " bytes; the links of the connection carry " + std::to_string(stackBytes) +
                            " (acquireCallStacks gives such stacks)");
            }
            if ((reply.result.capacity() != stackBytes) || (reply.returnedArguments.capacity() != stackBytes))
            {
                failInvalid("the reply stacks do not hold the " + std::to_string(stackBytes) +
                            " bytes the links of the connection carry (acquireCallStacks gives such stacks)");
            }
        }

        /// How messages name a request.
        std::string requestLabel(const RequestHead& head)
        {
            if ((head.functionName != nullptr) && (head.functionName[0] != '\0'))
            {
                return std::string{"call of "} + head.functionName;
            }
            if ((head.callbackTypeName != nullptr) && (head.callbackTypeName[0] != '\0'))
            {
                return std::string{"callback of type "} + head.callbackTypeName;
            }
            return std::string{"request"};
        }

        /// Throws the exception for a Failure reply with `code` and the peer's `text`.
        [[noreturn]] void failRemote(const FailureCode code, const std::string& text, const std::string& label)
        {
            switch (code)
            {
            case FailureCode::Stopping:
                // Never dispatched, so not a remote failure.
                fail<TransportError>(LastErrorCode::Closed, "the " + label + " was refused: the server is stopping");
            case FailureCode::DepthExceeded:
                fail<RemoteError>(LastErrorCode::Exhausted, "the peer refused the " + label + ": " + text);
            case FailureCode::SignatureMismatch:
                fail<RpcError>(LastErrorCode::ProtocolMismatch,
                               "the peer refused the " + label + " for a signature mismatch: " + text);
            case FailureCode::NotBound:
                fail<RpcError>(LastErrorCode::InvalidName, "the peer refused the " + label + ": " + text);
            case FailureCode::Released:
                fail<TransportError>(LastErrorCode::Closed, "the peer refused the " + label + ": " + text);
            case FailureCode::Exception:
            case FailureCode::UnknownException:
                fail<RemoteError>(LastErrorCode::Remote, "the " + label + " failed on the peer: " + text);
            case FailureCode::None:
            default:
                fail<TransportError>(LastErrorCode::ProtocolMismatch,
                                     "the peer answered the " + label + " with the unknown failure code " +
                                         std::to_string(static_cast<std::uint32_t>(code)));
            }
        }

        void clearStacks(CallStacks& stacks) noexcept
        {
            stacks.arguments.clear();
            stacks.returnedArguments.clear();
            stacks.result.clear();
        }

        /// Leases the cached stacks of connection `serial` at `depth`, created with `stackBytes` on first use. A set
        /// that is leased already gives a temporary one instead.
        CallStacksLease leaseStacks(ThreadState& state, const std::uint64_t serial, const std::uint32_t depth,
                                    const std::size_t stackBytes)
        {
            for (CachedStacks& cached : state.stacks)
            {
                if ((cached.connectionSerial == serial) && (cached.depth == depth))
                {
                    if (cached.leases != 0U)
                    {
                        return CallStacksLeaseAccess::make(new CallStacks{stackBytes}, true);
                    }
                    ++cached.leases;
                    clearStacks(*cached.stacks);
                    return CallStacksLeaseAccess::make(cached.stacks.get(), false);
                }
            }
            std::unique_ptr<CallStacks> created = std::make_unique<CallStacks>(stackBytes);
            CallStacks* const stacks = created.get();
            state.stacks.push_back(CachedStacks{serial, depth, 1U, std::move(created)});
            return CallStacksLeaseAccess::make(stacks, false);
        }

        /// Depth of the thread's next request on connection `serial`: one below the innermost request of it the
        /// thread dispatches, else 1.
        std::uint32_t nextDepth(const ThreadState& state, const std::uint64_t serial) noexcept
        {
            for (auto entry = state.dispatchStack.rbegin(); entry != state.dispatchStack.rend(); ++entry)
            {
                if (entry->connectionSerial == serial)
                {
                    return entry->depth + 1U;
                }
            }
            return 1U;
        }

        /// The thread's own link of `connection`, created on first use and replaced when it closed.
        Route ownRoute(ThreadState& state, const std::shared_ptr<Connection>& connection)
        {
            const std::uint64_t serial = connection->serial();
            // An outer call of this thread may still use entries; only the outermost one prunes.
            if (state.activeCalls == 1U)
            {
                pruneRegistry(state);
            }
            RegistryEntry* const entry = findRegistryEntry(state, serial);
            if (entry != nullptr)
            {
                std::shared_ptr<Link> link = entry->link.lock();
                if ((link != nullptr) && (!link->closed()))
                {
                    return Route{std::move(link), LinkSide::Initiator, 1U, true};
                }
            }
            else
            {
                // Before the link exists, so recording it cannot fail.
                state.registry.reserve(state.registry.size() + 1U);
            }
            std::shared_ptr<Link> link = connection->openThreadLink();
            if (entry != nullptr)
            {
                // A link closed before anything was sent on it is replaced.
                entry->link = link;
            }
            else
            {
                state.registry.push_back(RegistryEntry{serial, connection, link});
            }
            return Route{std::move(link), LinkSide::Initiator, 1U, true};
        }

        /// The link and depth of a request of the calling thread on `connection`: the link of the innermost
        /// request of the connection that the thread dispatches, whose peer waits for its reply there, else the
        /// thread's own link.
        Route routeRequest(ThreadState& state, const std::shared_ptr<Connection>& connection)
        {
            const std::uint64_t serial = connection->serial();
            for (auto entry = state.dispatchStack.rbegin(); entry != state.dispatchStack.rend(); ++entry)
            {
                if (entry->connectionSerial == serial)
                {
                    return Route{entry->link, entry->side, entry->depth + 1U, false};
                }
            }
            return ownRoute(state, connection);
        }

        /// Answers a request of `connection` at the `side` end of `link` with Failure(`code`).
        bool sendFailure(Connection& connection, Link& link, const LinkSide side, const std::uint32_t depth,
                         const FailureCode code, const char* const text)
        {
            if (code != FailureCode::Stopping)
            {
                connection.countFailedDispatch();
            }
            const OutgoingMessage reply{
                MessageKind::Failure, depth, 0U, 0U, code, 0U, nullptr, nullptr, nullptr, 0U, text, nullptr, nullptr};
            return link.send(side, reply) == SendResult::Sent;
        }

        /// Dispatches the request waiting at the `side` end of `link`, then sends the reply as
        /// the very last step. With `stopping`, the request is refused with Failure(Stopping) instead. Returns false
        /// when the reply could not be delivered because the link closed.
        bool handleRequest(ThreadState& state, Connection& connection, const std::shared_ptr<Link>& link,
                           const LinkSide side, const MessageHeader& snapshot, const bool stopping)
        {
            const std::uint32_t depth = snapshot.depth;
            if (stopping)
            {
                link->consume(side);
                return sendFailure(connection, *link, side, depth, FailureCode::Stopping, "the server is stopping");
            }
            if (depth > MaxFrameDepth)
            {
                // A local limit, not a protocol violation.
                link->consume(side);
                const std::string text = "the request depth " + std::to_string(depth) +
                                         " exceeds MPCABI_MAX_FRAME_DEPTH = " + std::to_string(MaxFrameDepth);
                return sendFailure(connection, *link, side, depth, FailureCode::DepthExceeded, text.c_str());
            }
            CallStacksLease lease{};
            try
            {
                lease = leaseStacks(state, connection.serial(), depth, connection.stackBytes());
                link->readRegion(side, snapshot.regionA, false, lease.stacks().arguments);
            }
            catch (const std::exception& error)
            {
                link->consume(side);
                return sendFailure(connection, *link, side, depth, FailureCode::Exception, error.what());
            }
            link->consume(side);

            CallStacks& stacks = lease.stacks();
            const RequestView view{static_cast<MessageKind>(snapshot.kind),
                                   depth,
                                   snapshot.functionName.data(),
                                   snapshot.callbackTypeName.data(),
                                   snapshot.callbackObjectId,
                                   snapshot.fingerprint,
                                   snapshot.pointerCopies.data(),
                                   snapshot.pointerCopyCount,
                                   snapshot.flags};
            const ConnectionInfo info = connection.info();
            // A server connection's close path waits for the dispatches in progress and refuses later ones, so that
            // onDisconnect follows the last one.
            if (!connection.beginDispatch())
            {
                return sendFailure(connection, *link, side, depth, FailureCode::Stopping, "the connection is closing");
            }
            // Keeps the code and text of a failure once the exception is gone, in a fixed buffer.
            DispatchFailure failure{FailureCode::None, nullptr};
            try
            {
                const DispatchScope scope{state, DispatchEntry{connection.serial(), &connection, link, side, depth,
                                                               info.context, &stacks.arguments,
                                                               connection.dispatchConnectionId()}};
                IncomingRequest incoming{view, stacks.arguments, stacks.result, info, connection};
                connection.dispatch(incoming);
            }
            catch (const DispatchFailure& refusal)
            {
                failure = DispatchFailure{
                    (refusal.code() == FailureCode::None) ? FailureCode::Exception : refusal.code(), refusal.what()};
            }
            catch (const std::exception& error)
            {
                failure = DispatchFailure{FailureCode::Exception, error.what()};
            }
            catch (...)
            {
                failure = DispatchFailure{FailureCode::UnknownException,
                                          "the handler threw an exception that is not a std::exception"};
            }
            connection.endDispatch();
            // The handler and the dispatch entry are gone; the reply is the last step.
            if (failure.code() != FailureCode::None)
            {
                return sendFailure(connection, *link, side, depth, failure.code(), failure.what());
            }
            const bool copyBack = (snapshot.flags & MessageCopyBack) != 0U;
            const OutgoingMessage reply{MessageKind::Return,
                                        depth,
                                        0U,
                                        0U,
                                        FailureCode::None,
                                        0U,
                                        nullptr,
                                        nullptr,
                                        nullptr,
                                        0U,
                                        nullptr,
                                        copyBack ? &stacks.arguments : nullptr,
                                        &stacks.result};
            return link->send(side, reply) == SendResult::Sent;
        }

        /// Waits at the `side` end of `link` for the reply at `depth` and copies it into `reply`. A request
        /// at depth + 1 is the peer calling back while it serves this thread's request: it is dispatched here, on the
        /// waiting thread, and the wait goes on. Returns false, after closing the link, at `deadline` (call()).
        bool waitForReply(ThreadState& state, Connection& connection, const std::shared_ptr<Link>& link,
                          const LinkSide side, const std::uint32_t depth, CallStacks& reply, const RequestHead& head,
                          const Clock::time_point deadline)
        {
            MessageHeader snapshot;
            try
            {
                for (;;)
                {
                    std::uint32_t observed = 0U;
                    const ReceiveResult received = link->receive(side, snapshot, observed, deadline, false);
                    const bool nested = (received == ReceiveResult::Message) && isRequestKind(snapshot.kind) &&
                                        (snapshot.depth == (depth + 1U));
                    if ((received == ReceiveResult::TimedOut) || (nested && (Clock::now() >= deadline)))
                    {
                        // A late reply would leave the link out of step.
                        link->closeLocal();
                        return false;
                    }
                    if (received != ReceiveResult::Message)
                    {
                        fail<TransportError>(LastErrorCode::Closed, "the connection closed during the " +
                                                                        requestLabel(head) +
                                                                        "; its outcome is unknown");
                    }
                    if (nested)
                    {
                        // Nested requests are served whatever STOPPING says, so a dispatch in progress at a server
                        // stop finishes. A reply that cannot be sent leaves the link closed, and the next
                        // receive reports it.
                        static_cast<void>(handleRequest(state, connection, link, side, snapshot, false));
                        continue;
                    }
                    const auto kind = static_cast<MessageKind>(snapshot.kind);
                    if (((kind != MessageKind::Return) && (kind != MessageKind::Failure)) || (snapshot.depth != depth))
                    {
                        link->violation("a message of kind " + std::to_string(snapshot.kind) + " at depth " +
                                        std::to_string(snapshot.depth) + " arrived while the reply at depth " +
                                        std::to_string(depth) + " was due");
                    }
                    if (kind == MessageKind::Failure)
                    {
                        link->consume(side);
                        break;
                    }
                    if ((head.flags & MessageCopyBack) != 0U)
                    {
                        link->readRegion(side, snapshot.regionA, false, reply.returnedArguments);
                    }
                    link->readRegion(side, snapshot.regionB, true, reply.result);
                    link->consume(side);
                    return true;
                }
            }
            catch (...)
            {
                // The link is out of step, and the peer may wait for a reply this thread owes.
                link->closeLocal();
                throw;
            }
            // Outside the try: the reply was consumed, so the link stays in step.
            failRemote(static_cast<FailureCode>(snapshot.failureCode), snapshot.errorText.data(), requestLabel(head));
        }

        /// The responder loop on the responder end of `link`.
        void respond(Connection& connection, const std::shared_ptr<Link>& link, Clock::time_point deadline)
        {
            ThreadState& state = threadState();
            MessageHeader snapshot;
            for (;;)
            {
                std::uint32_t observed = 0U;
                switch (link->receive(LinkSide::Responder, snapshot, observed, deadline, true))
                {
                case ReceiveResult::Closed:
                case ReceiveResult::Stopping:
                    return;
                case ReceiveResult::TimedOut:
                    // Nobody attached the link in time. Once it is attached, the waits have no deadline.
                    if (link->abandon())
                    {
                        return;
                    }
                    deadline = Clock::time_point::max();
                    continue;
                case ReceiveResult::Message:
                    break;
                }
                // A message comes only from an attached initiator.
                deadline = Clock::time_point::max();
                if ((!isRequestKind(snapshot.kind)) || (snapshot.depth != 1U))
                {
                    link->violation("a message of kind " + std::to_string(snapshot.kind) + " at depth " +
                                    std::to_string(snapshot.depth) + " arrived where a request at depth 1 was due");
                }
                if (!handleRequest(state, connection, link, LinkSide::Responder, snapshot,
                                   (observed & MailboxStopping) != 0U))
                {
                    return;
                }
            }
        }

        const DispatchEntry* innermostDispatch() noexcept
        {
            const ThreadState* const state = threadStateIfAny();
            return ((state == nullptr) || state->dispatchStack.empty()) ? nullptr : &state->dispatchStack.back();
        }
    } // namespace

    CallStacksLease::CallStacksLease() noexcept : stacks_{nullptr}, owned_{false} {}

    CallStacksLease::CallStacksLease(CallStacks* const stacks, const bool owned) noexcept
        : stacks_{stacks}, owned_{owned}
    {
    }

    CallStacksLease::~CallStacksLease() noexcept
    {
        release();
    }

    CallStacksLease::CallStacksLease(CallStacksLease&& other) noexcept : stacks_{other.stacks_}, owned_{other.owned_}
    {
        other.stacks_ = nullptr;
        other.owned_ = false;
    }

    CallStacksLease& CallStacksLease::operator=(CallStacksLease&& other) noexcept
    {
        if (this != &other)
        {
            release();
            stacks_ = other.stacks_;
            owned_ = other.owned_;
            other.stacks_ = nullptr;
            other.owned_ = false;
        }
        return *this;
    }

    CallStacks& CallStacksLease::stacks() noexcept
    {
        return *stacks_;
    }

    void CallStacksLease::release() noexcept
    {
        CallStacks* const stacks = stacks_;
        const bool owned = owned_;
        stacks_ = nullptr;
        owned_ = false;
        if (stacks == nullptr)
        {
            return;
        }
        if (owned)
        {
            delete stacks;
            return;
        }
        ThreadState* const state = threadStateIfAny();
        if (state == nullptr)
        {
            // The thread-exit hook handed the stacks of live leases over to them.
            if (threadExiting())
            {
                delete stacks;
            }
            return;
        }
        for (CachedStacks& cached : state->stacks)
        {
            if (cached.stacks.get() == stacks)
            {
                --cached.leases;
                return;
            }
        }
    }

    DispatchFailure::DispatchFailure(const FailureCode code, const char* const text) noexcept : code_{code}, text_{}
    {
        if (text != nullptr)
        {
            for (std::size_t index = 0U; ((index + 1U) < ErrorTextBytes) && (text[index] != '\0'); ++index)
            {
                text_[index] = text[index];
            }
        }
    }

    FailureCode DispatchFailure::code() const noexcept
    {
        return code_;
    }

    const char* DispatchFailure::what() const noexcept
    {
        return text_;
    }

    CallStacksLease acquireCallStacks(Connection& connection)
    {
        try
        {
            if (connection.forkGeneration() != currentForkGeneration())
            {
                fail<TransportError>(LastErrorCode::Closed,
                                     "the connection was created before fork; it is not usable in this process");
            }
            ThreadState& state = threadState();
            const std::uint64_t serial = connection.serial();
            return leaseStacks(state, serial, nextDepth(state, serial), connection.stackBytes());
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    bool call(Connection& connection, const RequestHead& head, SharedStack& arguments, CallStacks& reply,
              const std::chrono::milliseconds timeout)
    {
        try
        {
            // Pinned for the whole call, so that a close or the owner's release on another thread cannot free it.
            const std::shared_ptr<Connection> pinned = connection.shared_from_this();
            if (connection.forkGeneration() != currentForkGeneration())
            {
                fail<TransportError>(LastErrorCode::Closed,
                                     "the connection was created before fork; it is not usable in this process");
            }
            if (connection.state() != ConnectionState::Open)
            {
                fail<TransportError>(LastErrorCode::Closed,
                                     "connection " + std::to_string(connection.connectionId()) + " is closed");
            }
            ThreadState& state = threadState();
            // A watcher relays the link-request outcomes of its connection, so it would wait for itself.
            if (isWatcher(state.libraryRole))
            {
                fail<RpcError>(LastErrorCode::RuntimeError, "watcher threads cannot make calls");
            }
            validateRequest(head, arguments, reply, connection.stackBytes());
            const ActiveCall active{state};
            Route route = routeRequest(state, pinned);
            if (route.depth > MaxFrameDepth)
            {
                fail<RpcError>(LastErrorCode::Exhausted,
                               "a request at depth " + std::to_string(route.depth) +
                                   " exceeds MPCABI_MAX_FRAME_DEPTH = " + std::to_string(MaxFrameDepth));
            }
            const OutgoingMessage request{head.kind,
                                          route.depth,
                                          head.fingerprint,
                                          head.callbackObjectId,
                                          FailureCode::None,
                                          head.flags,
                                          head.functionName,
                                          head.callbackTypeName,
                                          head.pointerCopies,
                                          head.pointerCopyCount,
                                          nullptr,
                                          &arguments,
                                          nullptr};
            if (route.link->send(route.side, request) == SendResult::NotDelivered)
            {
                // The link closed before the request was published, so the peer got nothing and the outcome is
                // known: the thread's own link is replaced once. A nested request never is.
                if (route.own)
                {
                    route = ownRoute(state, pinned);
                }
                if ((!route.own) || (route.link->send(route.side, request) == SendResult::NotDelivered))
                {
                    fail<TransportError>(LastErrorCode::Closed,
                                         "the connection closed before the " + requestLabel(head) + " was sent");
                }
            }
            // Client::get() takes at most 1 h, so the sum cannot overflow.
            const Clock::time_point deadline =
                (timeout == NoTimeout) ? Clock::time_point::max() : (Clock::now() + timeout);
            return waitForReply(state, connection, route.link, route.side, route.depth, reply, head, deadline);
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    void serveLink(Connection& connection, const std::shared_ptr<Link>& link,
                   const std::chrono::steady_clock::time_point firstMessageDeadline) noexcept
    {
        try
        {
            respond(connection, link, firstMessageDeadline);
        }
        catch (...) // NOLINT(bugprone-empty-catch): a transport failure closed the link; the close below does the rest
        {
        }
        // The initiator's waits end, so its calls fail instead of hanging.
        link->closeLocal();
    }

    void* currentContext() noexcept
    {
        const DispatchEntry* const entry = innermostDispatch();
        return (entry != nullptr) ? entry->context : contextOverride();
    }

    SharedStack* currentArguments() noexcept
    {
        const DispatchEntry* const entry = innermostDispatch();
        return (entry != nullptr) ? entry->arguments : nullptr;
    }

    std::uint32_t currentConnectionId() noexcept
    {
        const ThreadState* const state = threadStateIfAny();
        if (state != nullptr)
        {
            // A client-side dispatch, such as a callback that a server function makes through a Client, has id 0.
            for (auto entry = state->dispatchStack.rbegin(); entry != state->dispatchStack.rend(); ++entry)
            {
                if (entry->connectionId != 0U)
                {
                    return entry->connectionId;
                }
            }
        }
        return 0U;
    }

    Connection* currentDispatchConnection() noexcept
    {
        const DispatchEntry* const entry = innermostDispatch();
        return (entry != nullptr) ? entry->connection : nullptr;
    }

    void releaseCurrentThreadLink(Connection& connection) noexcept
    {
        ThreadState* const state = threadStateIfAny();
        if ((state == nullptr) || (connection.forkGeneration() != currentForkGeneration()))
        {
            return;
        }
        const std::shared_ptr<Link> link = forgetConnection(*state, connection.serial());
        if (link != nullptr)
        {
            // The server thread paired with the link sees it closed and ends.
            link->closeLocal();
            connection.removeLink(*link);
        }
    }

    std::shared_ptr<Link> LinkTestAccess::threadLink(const Connection& connection) noexcept
    {
        ThreadState* const state = threadStateIfAny();
        if (state == nullptr)
        {
            return nullptr;
        }
        const RegistryEntry* const entry = findRegistryEntry(*state, connection.serial());
        return (entry == nullptr) ? nullptr : entry->link.lock();
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
