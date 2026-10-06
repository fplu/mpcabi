// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from listener.hpp.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_initialization.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/detail/fixed_string.hpp>
#include <mpcabi/rpc/detail/handshake.hpp>
#include <mpcabi/rpc/detail/validation.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/thread/shared_sync.hpp>
#include <string>
#include <string_view>

namespace mpcabi
{

    /// Identifies the state of one listener slot.
    enum class ListenerSlotState : std::uint32_t
    {
        Free = 0U,
        Requested = 1U,
        Creating = 2U,
        Accepted = 3U,
        Closed = 4U
    };

    /// Stores one pending or accepted client session request.
    struct ListenerSlot final
    {
        /// Slot state shared by client and listener.
        std::atomic<std::uint32_t> state;

        /// Assigned session identifier.
        std::uint64_t sessionId;

        /// Server-selected fixed queue capacity for the session.
        std::uint32_t queueCapacity;

        /// Server-selected logical stack size for the session.
        std::uint32_t stackBytes;

        /// Shared-memory name of the dedicated session channel.
        std::array<char, MaxEndpointNameBytes> sessionEndpoint;
    };

    /// Stores the shared-memory listener control plane.
    struct ListenerState final
    {
        /// Initialization marker.
        std::atomic<std::uint32_t> magic;

        /// Initialization state used to serialize construction across processes.
        std::atomic<std::uint32_t> initState;

        /// Listener layout version.
        std::atomic<std::uint32_t> protocolVersion;

        /// Process-shared mutex protecting slot allocation and accept.
        thread::SharedPriorityMutexWord mutex;

        /// Notifies the listener when a client publishes a request.
        thread::SharedConditionVariableWord requestCondition;

        /// Notifies a client when its slot is accepted.
        thread::SharedConditionVariableWord acceptedCondition;

        /// Manual-reset event set while at least one request is pending.
        thread::SharedEventWord requestEvent;

        /// Non-zero when the listener should unblock and stop accepting.
        std::atomic<std::uint32_t> stopRequested;

        /// Next session identifier.
        std::atomic<std::uint64_t> nextSessionId;

        /// Fixed set of pending client connection-request slots.
        std::array<ListenerSlot, MaxPendingConnectionCount> slots;
    };

    /// Describes one accepted client session.
    struct AcceptedSession final
    {
        /// Shared-memory name of the dedicated session channel.
        std::array<char, MaxEndpointNameBytes> endpoint;

        /// Fixed queue capacity for the session channel.
        std::size_t queueCapacity;

        /// Server-selected logical stack size for the session.
        std::size_t stackBytes;

        /// Listener slot index used by the client.
        std::size_t slotIndex;
    };

    /// Validates a public endpoint name before it is copied into owning storage.
    inline std::string checkedEndpointName(const char* const endpoint)
    {
        if (!os::isValidObjectName(endpoint))
        {
            throw TransportError{"endpoint name is invalid"};
        }
        return std::string{endpoint};
    }

    namespace detail
    {
        /// Returns the integer representation stored in a listener-slot state atomic.
        constexpr std::uint32_t listenerSlotStateValue(const ListenerSlotState state) noexcept
        {
            return static_cast<std::uint32_t>(state);
        }

        /// Returns the current state of one listener slot.
        inline ListenerSlotState loadListenerSlotState(const ListenerSlot& slot) noexcept
        {
            return static_cast<ListenerSlotState>(slot.state.load(std::memory_order_acquire));
        }

        /// Publishes a new state for one listener slot.
        inline void storeListenerSlotState(ListenerSlot& slot, const ListenerSlotState state) noexcept
        {
            slot.state.store(listenerSlotStateValue(state), std::memory_order_release);
        }

        /// Clears metadata owned by a free or closed listener slot.
        inline void clearListenerSlotPayload(ListenerSlot& slot) noexcept
        {
            slot.sessionId = 0U;
            slot.queueCapacity = 0U;
            slot.stackBytes = 0U;
            slot.sessionEndpoint.fill('\0');
        }

        /// Reconstructs one free listener slot in freshly initialized shared storage.
        inline void prepareFreeListenerSlot(ListenerSlot& slot) noexcept
        {
            new (&slot.state) std::atomic<std::uint32_t>{listenerSlotStateValue(ListenerSlotState::Free)};
            clearListenerSlotPayload(slot);
        }

        /// Publishes a terminal state for a server-owned slot only while accept creation owns it.
        inline bool completeCreatingListenerSlotLocked(ListenerSlot& slot,
                                                       const ListenerSlotState terminalState) noexcept
        {
            if (loadListenerSlotState(slot) != ListenerSlotState::Creating)
            {
                return false;
            }
            storeListenerSlotState(slot, terminalState);
            return true;
        }

        /// Returns true while a listener slot still represents an in-progress session request.
        inline bool isPendingListenerSlotState(const ListenerSlotState state) noexcept
        {
            return (state == ListenerSlotState::Requested) || (state == ListenerSlotState::Creating);
        }

        /// Closes all in-progress session requests while the listener mutex is held.
        inline void closePendingListenerSlotsLocked(ListenerState& state) noexcept
        {
            for (ListenerSlot& slot : state.slots)
            {
                if (isPendingListenerSlotState(loadListenerSlotState(slot)))
                {
                    storeListenerSlotState(slot, ListenerSlotState::Closed);
                }
            }
        }
    } // namespace detail

    /// Initializes all listener fields after this process won shared initialization ownership.
    inline void initializeListenerState(ListenerState& state, const std::string_view endpoint)
    {
        new (&state.magic) std::atomic<std::uint32_t>{0U};
        new (&state.protocolVersion) std::atomic<std::uint32_t>{ProtocolVersion};
        thread::prepareSharedPriorityMutexWordStorage(state.mutex);
        thread::prepareSharedConditionVariableWordStorage(state.requestCondition);
        thread::prepareSharedConditionVariableWordStorage(state.acceptedCondition);
        thread::prepareSharedEventWordStorage(state.requestEvent);
        const std::string ownedEndpoint{endpoint};
        thread::initializeSharedPriorityMutex(state.mutex, (ownedEndpoint + ".listener.mutex").c_str());
        thread::initializeSharedConditionVariable(state.requestCondition,
                                                  (ownedEndpoint + ".listener.request_cv").c_str());
        thread::initializeSharedConditionVariable(state.acceptedCondition,
                                                  (ownedEndpoint + ".listener.accepted_cv").c_str());
        thread::initializeSharedEvent(state.requestEvent, (ownedEndpoint + ".listener.request_event").c_str(), false);
        new (&state.stopRequested) std::atomic<std::uint32_t>{0U};
        new (&state.nextSessionId) std::atomic<std::uint64_t>{1U};
        for (ListenerSlot& slot : state.slots)
        {
            detail::prepareFreeListenerSlot(slot);
        }
    }

    /// Owns the RAII listener side of an endpoint acceptor.
    class Listener final
    {
      public:
        /// Creates or opens a listener control plane for an endpoint.
        Listener(const char* const endpoint, const std::size_t queueCapacity,
                 const std::size_t stackBytes = DefaultStackBytes)
            : endpoint_{checkedEndpointName(endpoint)},
              memory_{os::SharedMemory::createNew(listenerName(endpoint_.c_str()), sizeof(ListenerState))},
              state_{static_cast<ListenerState*>(memory_.data())},
              queueCapacity_{detail::checkedSessionQueueCapacity(queueCapacity)},
              stackBytes_{detail::checkedStackBytes(stackBytes)}
        {
            initializeIfNeeded();
        }

        /// Releases the listener mapping.
        ~Listener() noexcept = default;

        Listener(const Listener&) = delete;
        Listener& operator=(const Listener&) = delete;

        /// Moves a listener.
        Listener(Listener&& other) noexcept = default;

        /// Move-assigns a listener.
        Listener& operator=(Listener&& other) noexcept = default;

        /// Blocks until one pending client request can be accepted.
        bool accept(AcceptedSession& session) noexcept
        {
            thread::SharedPriorityMutexRef mutex{state_->mutex};
            thread::SharedConditionVariableRef requestCondition{state_->requestCondition};
            thread::SharedPriorityMutexGuard guard{mutex};
            for (;;)
            {
                const std::size_t index = findRequestedSlotLocked();
                if (index < MaxPendingConnectionCount)
                {
                    acceptSlotLocked(index, session);
                    updateRequestEventLocked();
                    return true;
                }
                if (state_->stopRequested.load(std::memory_order_acquire) != 0U)
                {
                    return false;
                }
                requestCondition.wait(mutex);
            }
        }

        /// Attempts to accept one pending client request without blocking.
        bool tryAccept(AcceptedSession& session) noexcept
        {
            thread::SharedPriorityMutexRef mutex{state_->mutex};
            thread::SharedPriorityMutexGuard guard{mutex};
            const std::size_t index = findRequestedSlotLocked();
            if (index >= MaxPendingConnectionCount)
            {
                return false;
            }
            acceptSlotLocked(index, session);
            updateRequestEventLocked();
            return true;
        }

        /// Publishes a created session only if the client still owns the Creating slot.
        /// Returns false when cancellation or listener shutdown won the race and the worker must be discarded.
        bool tryCompleteAccept(const AcceptedSession& session) noexcept
        {
            thread::SharedPriorityMutexRef mutex{state_->mutex};
            thread::SharedConditionVariableRef acceptedCondition{state_->acceptedCondition};
            thread::SharedPriorityMutexGuard guard{mutex};
            ListenerSlot& slot = state_->slots[session.slotIndex];
            if (!detail::completeCreatingListenerSlotLocked(slot, ListenerSlotState::Accepted))
            {
                return false;
            }
            acceptedCondition.notifyAll();
            return true;
        }

        /// Compatibility wrapper for callers that do not need to observe an accept/cancel race.
        void completeAccept(const AcceptedSession& session) noexcept
        {
            static_cast<void>(tryCompleteAccept(session));
        }

        /// Publishes that a requested session could not be created.
        void rejectAccept(const AcceptedSession& session) noexcept
        {
            thread::SharedPriorityMutexRef mutex{state_->mutex};
            thread::SharedConditionVariableRef acceptedCondition{state_->acceptedCondition};
            thread::SharedPriorityMutexGuard guard{mutex};
            ListenerSlot& slot = state_->slots[session.slotIndex];
            if (detail::completeCreatingListenerSlotLocked(slot, ListenerSlotState::Closed))
            {
                acceptedCondition.notifyAll();
            }
        }

        /// Returns the configured default queue capacity.
        std::size_t queueCapacity() const noexcept
        {
            return queueCapacity_;
        }

        /// Returns the configured logical stack size exposed to accepted clients.
        std::size_t stackBytes() const noexcept
        {
            return stackBytes_;
        }

        /// Requests an accept loop wake-up for shutdown.
        static void requestStop(const char* const endpoint) noexcept
        {
            try
            {
                os::SharedMemory memory = os::SharedMemory::openExisting(listenerName(endpoint), sizeof(ListenerState));
                auto* const state = static_cast<ListenerState*>(memory.data());
                if (state->magic.load(std::memory_order_acquire) == ListenerMagic)
                {
                    thread::SharedPriorityMutexRef mutex{state->mutex};
                    thread::SharedConditionVariableRef requestCondition{state->requestCondition};
                    thread::SharedConditionVariableRef acceptedCondition{state->acceptedCondition};
                    thread::SharedPriorityMutexGuard guard{mutex};
                    state->stopRequested.store(1U, std::memory_order_release);
                    detail::closePendingListenerSlotsLocked(*state);
                    requestCondition.notifyAll();
                    acceptedCondition.notifyAll();
                }
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                // Best-effort cleanup from a noexcept path.
            }
        }

        /// Returns the shared-memory listener name for an endpoint.
        static std::string listenerName(const char* const endpoint)
        {
            return checkedEndpointName(endpoint) + ".listener";
        }

      private:

        /// Initializes listener memory once.
        void initializeIfNeeded()
        {
            os::prepareSharedInitializationState(state_->initState);
            const os::SharedInitializationRole role =
                os::acquireSharedInitialization(state_->initState, state_->magic, ListenerMagic);
            if (role == os::SharedInitializationRole::Opener)
            {
                if (state_->protocolVersion.load(std::memory_order_acquire) != ProtocolVersion)
                {
                    throw TransportError{"listener protocol version mismatch"};
                }
                return;
            }
            try
            {
                initializeListenerState(*state_, endpoint_);
                state_->magic.store(ListenerMagic, std::memory_order_release);
                os::publishSharedInitializationReady(state_->initState);
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                os::publishSharedInitializationFailed(state_->initState);
                throw;
            }
        }

        /// Returns the first pending client request slot, or MaxPendingConnectionCount when none is pending.
        std::size_t findRequestedSlotLocked() const noexcept
        {
            for (std::size_t index = 0U; index < MaxPendingConnectionCount; ++index)
            {
                if (detail::loadListenerSlotState(state_->slots[index]) == ListenerSlotState::Requested)
                {
                    return index;
                }
            }
            return MaxPendingConnectionCount;
        }

        /// Returns true when a client request is pending.
        bool hasRequestedSlotLocked() const noexcept
        {
            return findRequestedSlotLocked() < MaxPendingConnectionCount;
        }

        /// Accepts a known requested client slot while the listener mutex is held.
        void acceptSlotLocked(const std::size_t index, AcceptedSession& session) noexcept
        {
            ListenerSlot& slot = state_->slots[index];
            session.endpoint = slot.sessionEndpoint;
            session.queueCapacity = queueCapacity_;
            session.stackBytes = stackBytes_;
            session.slotIndex = index;
            slot.queueCapacity = static_cast<std::uint32_t>(queueCapacity_);
            slot.stackBytes = static_cast<std::uint32_t>(stackBytes_);
            detail::storeListenerSlotState(slot, ListenerSlotState::Creating);
        }

        /// Updates the manual-reset request event to match pending-request state.
        void updateRequestEventLocked() noexcept
        {
            thread::SharedEventRef event{state_->requestEvent};
            if (hasRequestedSlotLocked())
            {
                event.set();
            }
            else
            {
                event.reset();
            }
        }

        /// Public listener endpoint name.
        std::string endpoint_;

        /// Listener shared memory.
        os::SharedMemory memory_;

        /// Typed listener state.
        ListenerState* state_;

        /// Default queue capacity.
        std::size_t queueCapacity_;

        /// Server-selected logical stack size for each accepted session.
        std::size_t stackBytes_;
    };

    /// Connects a client to a listener and returns a dedicated session name.
    class ClientConnector final
    {
      public:
        /// Creates or opens the listener control plane for a client endpoint.
        explicit ClientConnector(const char* const endpoint,
                                 const HandshakeTimeout handshakeTimeout = HandshakeTimeout{})
            : endpoint_{checkedEndpointName(endpoint)}, memory_{openExistingListenerForConnection(endpoint_.c_str())},
              state_{static_cast<ListenerState*>(memory_.data())},
              queueCapacity_{DefaultQueueMessageCount}, handshakeTimeout_{handshakeTimeout},
              stackBytes_{DefaultStackBytes}, slotIndex_{MaxPendingConnectionCount}, sessionEndpoint_{}
        {
            initializeIfNeeded();
        }

        /// Releases the client listener slot when still owned.
        ~ClientConnector() noexcept
        {
            releaseSlot();
        }

        ClientConnector(const ClientConnector&) = delete;
        ClientConnector& operator=(const ClientConnector&) = delete;

        /// Moves a connector.
        ClientConnector(ClientConnector&& other) noexcept
            : endpoint_{std::move(other.endpoint_)}, memory_{std::move(other.memory_)}, state_{other.state_},
              queueCapacity_{other.queueCapacity_}, handshakeTimeout_{other.handshakeTimeout_},
              stackBytes_{other.stackBytes_}, slotIndex_{other.slotIndex_}, sessionEndpoint_{other.sessionEndpoint_}
        {
            other.state_ = nullptr;
            other.slotIndex_ = MaxPendingConnectionCount;
        }

        /// Move-assigns a connector.
        ClientConnector& operator=(ClientConnector&& other) noexcept
        {
            if (this != &other)
            {
                releaseSlot();
                endpoint_ = std::move(other.endpoint_);
                memory_ = std::move(other.memory_);
                state_ = other.state_;
                queueCapacity_ = other.queueCapacity_;
                handshakeTimeout_ = other.handshakeTimeout_;
                stackBytes_ = other.stackBytes_;
                slotIndex_ = other.slotIndex_;
                sessionEndpoint_ = other.sessionEndpoint_;
                other.state_ = nullptr;
                other.slotIndex_ = MaxPendingConnectionCount;
            }
            return *this;
        }

        /// Requests and waits for a dedicated server-side session.
        std::array<char, MaxEndpointNameBytes> connect()
        {
            const std::chrono::steady_clock::time_point deadline = detail::handshakeDeadline(handshakeTimeout_);
            allocateSlot(deadline);
            try
            {
                waitUntilAccepted(deadline);
            }
            catch (...)
            {
                releaseSlot();
                throw;
            }
            return sessionEndpoint_;
        }

        /// Returns the server-selected logical stack size for the accepted session.
        std::size_t stackBytes() const noexcept
        {
            return stackBytes_;
        }

        /// Returns the server-selected queue capacity for the accepted session.
        std::size_t queueCapacity() const noexcept
        {
            return queueCapacity_;
        }

      private:
        /// Opens an already-created server-owned listener.
        static os::SharedMemory openExistingListenerForConnection(const char* const endpoint)
        {
            return os::SharedMemory::openExisting(Listener::listenerName(endpoint), sizeof(ListenerState));
        }

        /// Waits until the server-owned listener control plane is initialized.
        void initializeIfNeeded()
        {
            os::prepareSharedInitializationState(state_->initState);
            const std::chrono::steady_clock::time_point deadline = detail::handshakeDeadline(handshakeTimeout_);
            for (;;)
            {
                const std::uint32_t current = state_->initState.load(std::memory_order_acquire);
                if (os::isSharedInitializationReady(current) &&
                    (state_->magic.load(std::memory_order_acquire) == ListenerMagic))
                {
                    if (state_->protocolVersion.load(std::memory_order_acquire) != ProtocolVersion)
                    {
                        throw TransportError{"listener protocol version mismatch"};
                    }
                    return;
                }
                if (os::isSharedInitializationFailed(current))
                {
                    throw TransportError{"listener initialization failed"};
                }
                if (detail::hasHandshakeExpired(deadline))
                {
                    mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::Timeout,
                                                 "timeout while waiting for listener initialization");
                    throw RpcError{"timeout while waiting for listener initialization"};
                }
                detail::sleepBeforeHandshakeRetry(deadline);
            }
        }

        /// Waits until the allocated slot is either accepted, closed, or timed out.
        void waitUntilAccepted(const std::chrono::steady_clock::time_point deadline)
        {
            thread::SharedPriorityMutexRef mutex{state_->mutex};
            thread::SharedConditionVariableRef acceptedCondition{state_->acceptedCondition};
            thread::SharedPriorityMutexGuard guard{mutex};
            for (;;)
            {
                const ListenerSlotState state = detail::loadListenerSlotState(state_->slots[slotIndex_]);
                if (state == ListenerSlotState::Accepted)
                {
                    const ListenerSlot& slot = state_->slots[slotIndex_];
                    queueCapacity_ = detail::checkedSessionQueueCapacity(static_cast<std::size_t>(slot.queueCapacity));
                    stackBytes_ = detail::checkedStackBytes(static_cast<std::size_t>(slot.stackBytes));
                    return;
                }
                if ((state == ListenerSlotState::Closed) || (state == ListenerSlotState::Free) ||
                    (state_->stopRequested.load(std::memory_order_acquire) != 0U))
                {
                    throw RpcError{"listener session creation failed"};
                }
                if (!acceptedCondition.waitUntil(mutex, deadline))
                {
                    mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::Timeout,
                                                 "listener connect timed out");
                    throw RpcError{"listener connect timed out"};
                }
            }
        }

        /// Allocates one listener slot and publishes a session request.
        void allocateSlot(const std::chrono::steady_clock::time_point deadline)
        {
            thread::SharedPriorityMutexRef mutex{state_->mutex};
            thread::SharedConditionVariableRef requestCondition{state_->requestCondition};
            thread::SharedEventRef requestEvent{state_->requestEvent};
            for (;;)
            {
                if (detail::hasHandshakeExpired(deadline))
                {
                    throwSlotAllocationTimeout();
                }
                {
                    thread::SharedPriorityMutexGuard guard{mutex};
                    if (state_->stopRequested.load(std::memory_order_acquire) != 0U)
                    {
                        throw RpcError{"listener is stopped"};
                    }
                    if (tryAllocateSlotLocked())
                    {
                        requestEvent.set();
                        requestCondition.notifyOne();
                        return;
                    }
                }
                detail::sleepBeforeHandshakeRetry(deadline);
            }
        }

        /// Tries to allocate one free slot while the listener mutex is held.
        bool tryAllocateSlotLocked()
        {
            for (std::size_t index = 0U; index < MaxPendingConnectionCount; ++index)
            {
                ListenerSlot& slot = state_->slots[index];
                if (detail::loadListenerSlotState(slot) == ListenerSlotState::Free)
                {
                    const std::uint64_t sessionId = state_->nextSessionId.fetch_add(1U, std::memory_order_relaxed);
                    slot.sessionId = sessionId;
                    writeSessionEndpoint(slot.sessionEndpoint, sessionId);
                    sessionEndpoint_ = slot.sessionEndpoint;
                    slotIndex_ = index;
                    detail::storeListenerSlotState(slot, ListenerSlotState::Requested);
                    return true;
                }
            }
            return false;
        }

        /// Throws the canonical listener-slot timeout error.
        [[noreturn]] static void throwSlotAllocationTimeout()
        {
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::Timeout,
                                         "listener client slot allocation timed out");
            throw RpcError{"listener client slot allocation timed out"};
        }

        /// Releases an allocated listener slot.
        void releaseSlot() noexcept
        {
            if ((state_ != nullptr) && (slotIndex_ < MaxPendingConnectionCount))
            {
                thread::SharedPriorityMutexRef mutex{state_->mutex};
                thread::SharedPriorityMutexGuard guard{mutex};
                ListenerSlot& slot = state_->slots[slotIndex_];
                detail::clearListenerSlotPayload(slot);
                detail::storeListenerSlotState(slot, ListenerSlotState::Free);
                sessionEndpoint_.fill('\0');
                slotIndex_ = MaxPendingConnectionCount;
            }
        }

        /// Writes a session endpoint name into a fixed buffer.
        void writeSessionEndpoint(std::array<char, MaxEndpointNameBytes>& destination, const std::uint64_t sessionId)
        {
            const std::string name =
                endpoint_ + ".session." + std::to_string(static_cast<unsigned long long>(sessionId));
            detail::copyCheckedCString(destination, name.c_str(), "session endpoint name is null",
                                       "session endpoint name is too long");
        }

        /// Public listener endpoint name.
        std::string endpoint_;

        /// Listener shared memory.
        os::SharedMemory memory_;

        /// Typed listener state.
        ListenerState* state_;

        /// Server-selected queue capacity reported for the accepted session.
        std::size_t queueCapacity_;

        /// Timeout budget for listener setup waits.
        HandshakeTimeout handshakeTimeout_;

        /// Server-selected logical stack size for the accepted session.
        std::size_t stackBytes_;

        /// Allocated listener request slot index.
        std::size_t slotIndex_;

        /// Dedicated session endpoint name.
        std::array<char, MaxEndpointNameBytes> sessionEndpoint_;
    };

} // namespace mpcabi
