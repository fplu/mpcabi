// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from channel.hpp.

#pragma once

#include <atomic>
#include <chrono>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_initialization.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/detail/handshake.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/wire.hpp>
#include <mpcabi/thread/shared_sync.hpp>
#include <new>
#include <string>
#include <string_view>

namespace mpcabi
{

    /// Identifies the local side of a two-party channel.
    enum class ChannelSide
    {
        Client,
        Server
    };

    /// Owns access to one shared-memory bidirectional session channel.
    class SharedChannel final
    {
      public:
        /// Creates or opens a shared channel with the supplied endpoint name and fixed queue capacity.
        SharedChannel(const std::string_view endpoint, const std::size_t queueCapacity, const ChannelSide side,
                      const HandshakeTimeout handshakeTimeout = HandshakeTimeout{})
            : endpoint_{endpoint}, memory_{}, state_{nullptr}, queueCapacity_{checkedQueueCapacity(queueCapacity)},
              handshakeTimeout_{handshakeTimeout}, side_{side}, owner_{side == ChannelSide::Server}
        {
            if (!os::isValidObjectName(endpoint_.c_str()))
            {
                throw TransportError{"channel endpoint name is invalid"};
            }
            memory_ = owner_ ? mpcabi::os::SharedMemory::createNew(endpoint, sizeof(ChannelState))
                             : openExistingForConnection(endpoint);
            state_ = static_cast<ChannelState*>(memory_.data());
            initializeIfNeeded();
            const std::uint32_t capacity = state_->queueCapacity.load(std::memory_order_acquire);
            if (capacity != static_cast<std::uint32_t>(queueCapacity_))
            {
                throw TransportError{"shared channel was opened with a different queue capacity"};
            }
        }

        /// Publishes local closure and wakes any peer/local waiters before unmapping the channel.
        ~SharedChannel() noexcept
        {
            close(side_);
        }

        SharedChannel(const SharedChannel&) = delete;
        SharedChannel& operator=(const SharedChannel&) = delete;

        /// Allocates a new conversation id from shared state.
        ConversationId allocateConversationId() noexcept
        {
            return state_->nextConversationId.fetch_add(1U, std::memory_order_relaxed);
        }

        /// Allocates a new frame id from shared state.
        FrameId allocateFrameId() noexcept
        {
            return state_->nextFrameId.fetch_add(1U, std::memory_order_relaxed);
        }

        /// Sends a message in the direction associated with the local side.
        ///
        /// This is an exactly-once blocking enqueue. Queue capacity is the transport backpressure mechanism. If either
        /// endpoint closes while a producer is blocked, the wait is released and TransportError is thrown.
        void send(const ChannelSide side, const WireMessage& message)
        {
            WireQueue& queue = outboundQueue(side);
            thread::SharedPriorityMutexRef mutex{queue.mutex};
            thread::SharedConditionVariableRef notFull{queue.notFull};
            thread::SharedConditionVariableRef notEmpty{queue.notEmpty};
            thread::SharedPriorityMutexGuard guard{mutex};
            while (isFull(queue) && !isClosedForSend(side))
            {
                notFull.wait(mutex);
            }
            if (isClosedForSend(side))
            {
                throwClosedTransport("cannot send on a closed shared channel");
            }
            pushLocked(queue, message);
            notEmpty.notifyOne();
            mpcabi::detail::clearLastError();
        }

        /// Receives a message from the peer direction.
        ///
        /// Messages already queued before peer closure are drained normally. Once the queue is empty and either side
        /// is closed, blocked receivers are released and TransportError is thrown.
        void receive(const ChannelSide side, WireMessage& message)
        {
            WireQueue& queue = inboundQueue(side);
            thread::SharedPriorityMutexRef mutex{queue.mutex};
            thread::SharedConditionVariableRef notFull{queue.notFull};
            thread::SharedConditionVariableRef notEmpty{queue.notEmpty};
            thread::SharedPriorityMutexGuard guard{mutex};
            while (isEmpty(queue) && !isClosedForReceive(side))
            {
                notEmpty.wait(mutex);
            }
            if (isEmpty(queue))
            {
                throwClosedTransport("peer closed shared channel");
            }
            popLocked(queue, message);
            notFull.notifyOne();
            mpcabi::detail::clearLastError();
        }

        /// Attempts to send a message without blocking. Returns false for a full or closed transport.
        bool trySend(const ChannelSide side, const WireMessage& message) noexcept
        {
            try
            {
                WireQueue& queue = outboundQueue(side);
                thread::SharedPriorityMutexRef mutex{queue.mutex};
                thread::SharedConditionVariableRef notEmpty{queue.notEmpty};
                thread::SharedPriorityMutexGuard guard{mutex};
                if (isFull(queue) || isClosedForSend(side))
                {
                    return false;
                }
                pushLocked(queue, message);
                notEmpty.notifyOne();
                return true;
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                return false;
            }
        }

        /// Attempts to receive a message from the peer direction. Queued messages remain readable after peer closure.
        bool tryReceive(const ChannelSide side, WireMessage& message) noexcept
        {
            try
            {
                WireQueue& queue = inboundQueue(side);
                thread::SharedPriorityMutexRef mutex{queue.mutex};
                thread::SharedConditionVariableRef notFull{queue.notFull};
                thread::SharedPriorityMutexGuard guard{mutex};
                if (isEmpty(queue))
                {
                    return false;
                }
                popLocked(queue, message);
                notFull.notifyOne();
                return true;
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                return false;
            }
        }

        /// Publishes permanent closure for one side and wakes blocked senders/receivers in both directions.
        void close(const ChannelSide side) noexcept
        {
            if (state_ == nullptr)
            {
                return;
            }
            localClosedFlag(side).store(1U, std::memory_order_release);
            notifyAllQueueWaiters(state_->clientToServer);
            notifyAllQueueWaiters(state_->serverToClient);
        }

        /// Returns true when the remote endpoint has published permanent closure.
        bool peerClosed(const ChannelSide side) const noexcept
        {
            return peerClosedFlag(side).load(std::memory_order_acquire) != 0U;
        }

        /// Returns true when this endpoint has published permanent closure.
        bool localClosed(const ChannelSide side) const noexcept
        {
            return localClosedFlag(side).load(std::memory_order_acquire) != 0U;
        }

        /// Returns the fixed queue capacity for this channel.
        std::size_t queueCapacity() const noexcept
        {
            return queueCapacity_;
        }

      private:
        /// Opens an already-created server-owned session object.
        static mpcabi::os::SharedMemory openExistingForConnection(const std::string_view endpoint)
        {
            return mpcabi::os::SharedMemory::openExisting(endpoint, sizeof(ChannelState));
        }

        /// Verifies and returns a supported queue capacity.
        static std::size_t checkedQueueCapacity(const std::size_t queueCapacity)
        {
            if ((queueCapacity == 0U) || (queueCapacity > MaxQueueMessageCount))
            {
                throw TransportError{"queue capacity is outside supported bounds"};
            }
            return queueCapacity;
        }

        /// Initializes shared state once.
        void initializeIfNeeded()
        {
            os::prepareSharedInitializationState(state_->initState);
            if (!owner_)
            {
                waitUntilInitialized();
                validateProtocol();
                return;
            }
            const os::SharedInitializationRole role =
                os::acquireSharedInitialization(state_->initState, state_->magic, ChannelMagic);
            if (role == os::SharedInitializationRole::Opener)
            {
                validateProtocol();
                return;
            }
            try
            {
                new (&state_->magic) std::atomic<std::uint32_t>{0U};
                new (&state_->protocolVersion) std::atomic<std::uint32_t>{ProtocolVersion};
                new (&state_->abiMarker) std::atomic<std::uint32_t>{AbiMarker};
                new (&state_->maxStackBytes) std::atomic<std::uint32_t>{static_cast<std::uint32_t>(MaxStackBytes)};
                new (&state_->nextConversationId) std::atomic<ConversationId>{1U};
                new (&state_->nextFrameId) std::atomic<FrameId>{1U};
                new (&state_->queueCapacity) std::atomic<std::uint32_t>{static_cast<std::uint32_t>(queueCapacity_)};
                new (&state_->clientClosed) std::atomic<std::uint32_t>{0U};
                new (&state_->serverClosed) std::atomic<std::uint32_t>{0U};
                initializeQueue(state_->clientToServer, endpoint_ + ".c2s");
                initializeQueue(state_->serverToClient, endpoint_ + ".s2c");
                state_->magic.store(ChannelMagic, std::memory_order_release);
                os::publishSharedInitializationReady(state_->initState);
            }
            catch (...)
            {
                os::publishSharedInitializationFailed(state_->initState);
                throw;
            }
        }

        /// Waits for the server owner to finish initializing the channel during connection setup.
        void waitUntilInitialized() const
        {
            const std::chrono::steady_clock::time_point deadline = detail::handshakeDeadline(handshakeTimeout_);
            for (;;)
            {
                const std::uint32_t current = state_->initState.load(std::memory_order_acquire);
                if (os::isSharedInitializationReady(current) &&
                    (state_->magic.load(std::memory_order_acquire) == ChannelMagic))
                {
                    return;
                }
                if (os::isSharedInitializationFailed(current))
                {
                    throw TransportError{"shared channel initialization failed"};
                }
                if (detail::hasHandshakeExpired(deadline))
                {
                    mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::Timeout,
                                                 "timeout while waiting for channel initialization");
                    throw TransportError{"timeout while waiting for channel initialization"};
                }
                detail::sleepBeforeHandshakeRetry(deadline);
            }
        }

        /// Validates the wire protocol stored in a previously initialized channel.
        void validateProtocol() const
        {
            if (state_->protocolVersion.load(std::memory_order_acquire) != ProtocolVersion)
            {
                mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::ProtocolMismatch,
                                             "channel protocol version mismatch");
                throw TransportError{"channel protocol version mismatch"};
            }
            if (state_->abiMarker.load(std::memory_order_acquire) != AbiMarker)
            {
                mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::ProtocolMismatch,
                                             "channel ABI marker mismatch");
                throw TransportError{"channel ABI marker mismatch"};
            }
            if (state_->maxStackBytes.load(std::memory_order_acquire) != MaxStackBytes)
            {
                mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::ProtocolMismatch,
                                             "channel stack capacity mismatch");
                throw TransportError{"channel stack capacity mismatch"};
            }
        }

        /// Initializes one wire queue in shared memory.
        static void initializeQueue(WireQueue& queue, const std::string_view prefix)
        {
            thread::prepareSharedPriorityMutexWordStorage(queue.mutex);
            thread::prepareSharedConditionVariableWordStorage(queue.notEmpty);
            thread::prepareSharedConditionVariableWordStorage(queue.notFull);
            const std::string ownedPrefix{prefix};
            thread::initializeSharedPriorityMutex(queue.mutex, (ownedPrefix + ".mutex").c_str());
            thread::initializeSharedConditionVariable(queue.notEmpty, (ownedPrefix + ".not_empty").c_str());
            thread::initializeSharedConditionVariable(queue.notFull, (ownedPrefix + ".not_full").c_str());
            queue.head = 0U;
            queue.tail = 0U;
            queue.count = 0U;
        }

        /// Returns the closure flag owned by a side.
        std::atomic<std::uint32_t>& localClosedFlag(const ChannelSide side) noexcept
        {
            return (side == ChannelSide::Client) ? state_->clientClosed : state_->serverClosed;
        }

        /// Returns the closure flag owned by a side.
        const std::atomic<std::uint32_t>& localClosedFlag(const ChannelSide side) const noexcept
        {
            return (side == ChannelSide::Client) ? state_->clientClosed : state_->serverClosed;
        }

        /// Returns the closure flag owned by the peer of a side.
        const std::atomic<std::uint32_t>& peerClosedFlag(const ChannelSide side) const noexcept
        {
            return (side == ChannelSide::Client) ? state_->serverClosed : state_->clientClosed;
        }

        /// Returns true when a sender must stop waiting for queue capacity.
        bool isClosedForSend(const ChannelSide side) const noexcept
        {
            return localClosed(side) || peerClosed(side);
        }

        /// Returns true when an empty inbound queue can no longer receive data.
        bool isClosedForReceive(const ChannelSide side) const noexcept
        {
            return localClosed(side) || peerClosed(side);
        }

        /// Wakes every waiter associated with one queue. Best effort for noexcept shutdown paths.
        static void notifyAllQueueWaiters(WireQueue& queue) noexcept
        {
            try
            {
                thread::SharedConditionVariableRef notEmpty{queue.notEmpty};
                thread::SharedConditionVariableRef notFull{queue.notFull};
                notEmpty.notifyAll();
                notFull.notifyAll();
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
            }
        }

        /// Records and throws the canonical closed-transport error.
        [[noreturn]] static void throwClosedTransport(const char* const message)
        {
            mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::RuntimeError, message);
            throw TransportError{message};
        }

        /// Returns the outbound queue for a side.
        WireQueue& outboundQueue(const ChannelSide side) noexcept
        {
            return (side == ChannelSide::Client) ? state_->clientToServer : state_->serverToClient;
        }

        /// Returns the inbound queue for a side.
        WireQueue& inboundQueue(const ChannelSide side) noexcept
        {
            return (side == ChannelSide::Client) ? state_->serverToClient : state_->clientToServer;
        }

        /// Returns the next ring-buffer index.
        std::uint32_t nextIndex(const std::uint32_t index) const noexcept
        {
            return (index + 1U) % static_cast<std::uint32_t>(queueCapacity_);
        }

        /// Returns true when a queue cannot accept another message.
        bool isFull(const WireQueue& queue) const noexcept
        {
            return queue.count >= queueCapacity_;
        }

        /// Returns true when a queue cannot provide a message.
        static bool isEmpty(const WireQueue& queue) noexcept
        {
            return queue.count == 0U;
        }

        /// Enqueues one message while the queue mutex is held.
        void pushLocked(WireQueue& queue, const WireMessage& message) noexcept
        {
            queue.messages[queue.tail] = message;
            queue.tail = nextIndex(queue.tail);
            ++queue.count;
        }

        /// Dequeues one message while the queue mutex is held.
        void popLocked(WireQueue& queue, WireMessage& message) noexcept
        {
            message = queue.messages[queue.head];
            queue.head = nextIndex(queue.head);
            --queue.count;
        }

        /// Endpoint name used to derive synchronization object names.
        std::string endpoint_;

        /// Owned shared-memory mapping.
        mpcabi::os::SharedMemory memory_;

        /// Typed pointer into the channel state.
        ChannelState* state_;

        /// Fixed queue capacity used by both directions.
        std::size_t queueCapacity_;

        /// Timeout budget for channel setup waits.
        HandshakeTimeout handshakeTimeout_;

        /// Local endpoint side represented by this mapping.
        ChannelSide side_;

        /// True when this channel instance owns the named shared-memory object.
        bool owner_;
    };

} // namespace mpcabi
