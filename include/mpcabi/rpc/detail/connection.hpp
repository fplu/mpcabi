// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Connections: what both sides of a connection hold, the server's ServerCore with its accept thread and the watcher N
/// of each server connection, and the client's connection with its watcher M.
///
/// Lock order: ServerCore's mutex before a connection's mutex, never two connection mutexes at once, and a client's
/// post mutex before its connection's mutex. Nothing joins, waits on a shared word or another mutex's condition, calls
/// a handler or starts a thread while it holds one of them, except a poster that waits for room in the release ring
/// under the post mutex: close and server death wake it.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/liveness.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/control_block.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/library_thread.hpp>
#include <mpcabi/rpc/detail/listener.hpp>
#include <mpcabi/rpc/detail/names.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/settings.hpp>
#include <mpcabi/rpc/detail/shared_layout.hpp>
#include <mpcabi/thread/local_mutex.hpp>
#include <string>
#include <vector>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Liveness token role of the server in a control block; its watcher N holds it.
    constexpr std::uint32_t ServerTokenRole = 0U;

    /// Liveness token role of the client in a control block; its watcher M holds it.
    constexpr std::uint32_t ClientTokenRole = 1U;

    /// Bit of `state` in a mask of request states (Connection::sweepRequests).
    constexpr std::uint32_t requestStateBit(const RequestState state) noexcept
    {
        return 1U << static_cast<std::uint32_t>(state);
    }

    /// Responder side of a link request, once its answer to the request of `sequence` found `observed` in `slot`: an
    /// initiator that gave its claimed request up leaves the slot to the side that writes it last, which frees it here.
    inline void freeAbandonedRequest(LinkRequestSlot& slot, std::uint32_t observed,
                                     const std::uint32_t sequence) noexcept
    {
        if (observed == requestSlotWord(sequence, RequestState::Abandoned))
        {
            static_cast<void>(slot.state.compare_exchange_strong(
                observed, requestSlotWord(sequence, RequestState::Free), std::memory_order_acq_rel));
        }
    }

    /// The identity a PeerWatch takes for a process `record` names.
    inline mpcabi::os::ProcessIdentity processIdentityOf(const ProcessRecord& record) noexcept
    {
        return mpcabi::os::ProcessIdentity{record.processId, record.pidNamespace, record.startToken};
    }

    /// Start handshake of a library thread: hands the exception being handled to `ready`, translated to an RpcError.
    /// Call it only inside a catch block.
    inline void reportStartFailure(std::promise<void>& ready) noexcept
    {
        try
        {
            rethrowAsRpcError();
        }
        catch (...)
        {
            try
            {
                ready.set_exception(std::current_exception());
            }
            catch (...) // NOLINT(bugprone-empty-catch): only a promise that was already satisfied throws here
            {
            }
        }
    }

    /// Start handshake of a library thread: the thread is ready.
    inline void reportStarted(std::promise<void>& ready) noexcept
    {
        try
        {
            ready.set_value();
        }
        catch (...) // NOLINT(bugprone-empty-catch): only a promise that was already satisfied throws here
        {
        }
    }

    /// Life of a connection.
    enum class ConnectionState : std::uint8_t
    {
        /// Calls and link creations may start.
        Open,

        /// Client only: the server closed or died, or the client watcher could not watch it. Calls fail at once;
        /// close() still stops and joins the threads.
        Broken,

        /// A close is running: close() on the client, the close path of N on the server.
        Closing,

        /// Every thread of the connection was stopped; only the destructor remains.
        Closed
    };

    /// The outcome relay of one connection as an initiator sees it, read under the connection's mutex.
    struct RelayView final
    {
        /// Advanced by the watcher each time it loaded its doorbell to sleep on it, and by every sweep and close.
        std::uint64_t generation;

        /// The connection is Open and its watcher still relays outcomes: an initiator may wait for one.
        bool relaying;
    };

    /// What both sides of a connection hold: its identity, the mapped control block with its wait words, and the state,
    /// link table and outcome relay under one mutex. Created only by std::make_shared.
    class Connection : public std::enable_shared_from_this<Connection>
    {
      public:
        Connection(const Connection&) = delete;
        Connection& operator=(const Connection&) = delete;
        Connection(Connection&&) = delete;
        Connection& operator=(Connection&&) = delete;

        /// Never joins or waits.
        virtual ~Connection() noexcept;

        /// Process-unique serial (nextConnectionSerial()), never reused.
        std::uint64_t serial() const noexcept;

        MPCABI_API std::uint32_t connectionId() const noexcept;

        /// Instance nonce of the server; part of the names of the connection's objects.
        MPCABI_API std::uint64_t nonce() const noexcept;

        /// Stack size of every link: a multiple of 64.
        std::size_t stackBytes() const noexcept;

        /// currentForkGeneration() when the connection was created.
        std::uint64_t forkGeneration() const noexcept;

        MPCABI_API ControlBlock& controlBlock() noexcept;

        /// Endpoint of the server.
        const ObjectName& endpoint() const noexcept;

        MPCABI_API ConnectionState state() const noexcept;

        /// Adds `link` to the link table, which owns it, while the connection is Open; closed links leave the table
        /// first. Returns false once the connection is no longer Open: a close or the watcher's sweep would miss the
        /// link. Throws std::bad_alloc.
        bool addLink(std::shared_ptr<Link> link);

        /// Removes `link` from the link table.
        void removeLink(const Link& link) noexcept;

        /// Counts a dispatch of a request of the connection, around its handler. False, counting nothing, once the
        /// close path of a server connection waits for the dispatches (awaitDispatches()): the request is refused.
        bool beginDispatch() noexcept;

        /// Ends a dispatch that beginDispatch() counted.
        void endDispatch() noexcept;

        /// Hands a request that arrived on one of the connection's links to its ServerHandler or ClientHandler.
        virtual void dispatch(IncomingRequest& request) = 0;

        /// What a handler learns about the connection.
        virtual ConnectionInfo info() const noexcept = 0;

        /// What currentConnectionId() reports while a request of the connection is dispatched: its id on the server,
        /// 0 on the client.
        virtual std::uint32_t dispatchConnectionId() const noexcept = 0;

        /// Counts a Failure reply other than Stopping to a request of the connection: ServerStats::failedDispatches
        /// on the server, nothing on the client.
        virtual void countFailedDispatch() noexcept = 0;

        /// Creates the calling thread's own link of the connection and adds it to the link table: a call link on the
        /// client, a callback link on the server. Throws the mapped exception of a refusal.
        virtual std::shared_ptr<Link> openThreadLink() = 0;

        /// Advances the relay generation and wakes every thread that waits for a link-request outcome. Watchers call it
        /// each time they load their doorbell to sleep on it, and after every sweep and close.
        MPCABI_API void notifyRelay() noexcept;

        /// Initiator side of the relay. Read it before reading the request slot: an outcome that the slot does not show
        /// yet is rung later, after which the watcher advances the generation again.
        MPCABI_API RelayView relayView() const noexcept;

        /// Waits until the relay generation differs from `seen`, the connection leaves Open, the relay stops, or
        /// `deadline` passes (time_point::max(): no deadline). Returns the view at that point. The watcher of this side
        /// advances the generation for the outcomes, so the watcher itself must not wait here.
        MPCABI_API RelayView waitForRelay(std::uint64_t seen, std::chrono::steady_clock::time_point deadline) noexcept;

      protected:
        /// A request slot that reserveRequest() took.
        struct Reservation final
        {
            std::uint32_t index;

            /// Sequence of the slot word from Reserved on.
            std::uint32_t sequence;
        };

        /// Takes over `controlBlock`, whose mapping the connection keeps until it is destroyed.
        Connection(std::uint64_t serial, ControlBlock&& controlBlock);

        /// Initiator: under the mutex, while the connection is Open, moves the first Free request slot of `kind` to
        /// Reserved with the next sequence. Throws TransportError Closed when the connection is not Open, and RpcError
        /// Exhausted naming ServerOptions::maxLinksPerConnection when no slot is Free.
        Reservation reserveRequest(LinkKind kind);

        /// Initiator: waits through the relay until the request of `reserved`, published as Requested, reaches Done. At
        /// `deadline` it gives the request up and throws TransportError Timeout naming the handshake option; it first
        /// abandons `created`, the link this side made for the request (null: none), and waits on without a deadline
        /// when the responder side attached that link already. Throws TransportError Closed when the connection stops
        /// being Open or its relay stops, or the responder side already freed the slot of the link it made, the mapped
        /// exception of a rejection, and TransportError ProtocolMismatch when the slot word moved to another request or
        /// an unknown state. Frees the slot after a rejection while the connection is Open, and when it gives up a
        /// request nobody claimed; a claimed one stays Abandoned until the responder side answers and frees it
        /// (freeAbandonedRequest()).
        void awaitOutcome(LinkKind kind, const Reservation& reserved, std::chrono::steady_clock::time_point deadline,
                          Link* created);

        /// Closes every link of `links` (CLOSED on both mailboxes, wakes).
        static void closeLinks(const std::vector<std::shared_ptr<Link>>& links) noexcept;

        /// Moves every request slot of `kind` whose state is in `fromStates` (requestStateBit() values) to `to`,
        /// with whole-word CASes that keep the sequence; writes `reason` into the outcome first when `to` is Rejected.
        /// Returns how many slots it moved.
        std::uint32_t sweepRequests(LinkKind kind, std::uint32_t fromStates, RequestState to,
                                    LinkRejectReason reason) noexcept;

        /// Sets relayStopped_ and wakes the waiters: no outcome will be relayed any more.
        void stopRelay() noexcept;

        /// Server close path: makes beginDispatch() refuse, then waits until the dispatches in progress returned. A
        /// dispatch that never returns keeps it waiting.
        void awaitDispatches() noexcept;

        /// Whether this process is a fork child of the one that created the connection.
        bool inForkChild() const noexcept;

        const std::uint64_t serial_;
        const std::uint64_t forkGeneration_;
        ControlBlock controlBlock_;

        /// Dispatches in progress (beginDispatch()), plus a closed bit once awaitDispatches() runs.
        std::atomic<std::uint32_t> dispatches_;

        /// Guards the members below.
        mutable thread::LocalMutex mutex_;

        /// Signalled whenever the state, the relay generation or relayStopped_ changes, and when the last dispatch
        /// that awaitDispatches() waits for ends.
        std::condition_variable_any changed_;

        ConnectionState state_;
        std::uint64_t relayGeneration_;

        /// The watcher that relays outcomes to the initiators of this side has exited.
        bool relayStopped_;

        /// Links of the connection; the table owns them. Links enter it only while the connection is Open, so the
        /// close paths, which take or close the table, reach every link.
        std::vector<std::shared_ptr<Link>> links_;
    };

    /// What the ServerCore and its connections share. Connections keep it, so a server connection that outlives its
    /// core (the asynchronous callbacks) still finds the settings, the handler and the counters.
    struct ServerShared final
    {
        /// Copies `serverSettings`, keeping the security descriptor string in `securityDescriptor`.
        ServerShared(const char* serverEndpoint, const ServerSettings& serverSettings,
                     std::shared_ptr<ServerHandler> serverHandler, std::uint64_t serial);

        ServerShared(const ServerShared&) = delete;
        ServerShared& operator=(const ServerShared&) = delete;
        ServerShared(ServerShared&&) = delete;
        ServerShared& operator=(ServerShared&&) = delete;
        ~ServerShared() = default;

        /// Owns the string that settings.access.windowsSecurityDescriptor points to.
        std::string securityDescriptor;

        ServerSettings settings;

        /// Layout of every control block and link of the server.
        ControlBlockLayout layout;

        ObjectName endpoint;
        std::shared_ptr<ServerHandler> handler;

        /// Serial of the ServerCore. Every library thread of the server records it as its owner serial.
        std::uint64_t coreSerial;

        /// Instance nonce; set by the accept thread before it accepts any connection.
        std::uint64_t nonce;

        std::atomic<bool> stopping;

        /// Next connection id; only the accept thread uses it. 0 once every id was used.
        std::uint32_t nextConnectionId;

        /// Next link serial of a call or callback link. 0 once every serial was used.
        std::atomic<std::uint32_t> nextLinkSerial;

        // Statistics (ServerStats); ServerCore::stats() counts the callback links in the connections' tables instead.
        std::atomic<std::uint32_t> connections;
        std::atomic<std::uint32_t> callLinks;
        std::atomic<std::uint32_t> responderThreads;
        std::atomic<std::uint32_t> peakResponderThreads;
        std::atomic<std::uint64_t> acceptedConnections;
        std::atomic<std::uint64_t> rejectedConnections;
        std::atomic<std::uint64_t> rejectedLinks;
        std::atomic<std::uint64_t> brokenLinks;
        std::atomic<std::uint64_t> failedDispatches;

        /// Failure of the accept thread, written by it before it ends and read by joinServer once it joined it.
        bool failed;
        mpcabi::detail::LastErrorCode failureCode;
        std::string failureMessage;
    };

    /// The server side of one connection and its watcher N.
    ///
    /// The accept thread creates it, adds it to the core's connections before the client may use it, starts N and
    /// joins N once N finished. N holds the connection while it runs.
    class ServerConnection final : public Connection
    {
      public:
        ServerConnection(std::uint64_t serial, ControlBlock&& controlBlock, std::shared_ptr<ServerShared> shared,
                         std::weak_ptr<ServerCore> core, std::shared_ptr<void> context, const ConnectionInfo& info);

        ~ServerConnection() noexcept override;

        /// Accept thread: starts N and waits until N holds the server's liveness token. Returns false when N could
        /// not take it; N then ended and was joined. Throws RpcError when the thread cannot start.
        bool startWatcher();

        /// Accept thread: the client cancelled its connect before Accepted was published. N closes the connection.
        void abandon() noexcept;

        /// Rings N, so that it looks at the connection again (server stop).
        void ring() noexcept;

        /// Whether N ran its close path to the end, so the accept thread can join it.
        bool finished() const noexcept;

        /// Accept thread: waits for N to end.
        void joinWatcher() noexcept;

        const std::shared_ptr<void>& context() const noexcept;

        /// S_T: the server's handler.
        void dispatch(IncomingRequest& request) override;

        ConnectionInfo info() const noexcept override;
        std::uint32_t dispatchConnectionId() const noexcept override;
        void countFailedDispatch() noexcept override;

        /// The callback link of a server thread E: E creates it and puts it into the link table, then the client's
        /// watcher M starts the callback thread D_E that opens and serves it; E waits for that through the relay within
        /// the handshake timeout. Throws RpcError RuntimeError at once when the client registered no callbacks, and the
        /// mapped exception of a refusal.
        std::shared_ptr<Link> openThreadLink() override;

        /// Callback links in the link table that are not closed.
        std::uint32_t openCallbackLinks() const noexcept;

      private:
        /// N's record of a responder thread S_T and the call link it serves.
        struct Responder;

        /// Body of N.
        void runWatcher(std::promise<void>& ready) noexcept;

        /// Attach phase: returns true once the client attached and `peer` watches its token.
        bool awaitAttach(os::PeerWatch& peer) noexcept;

        /// Serves the attached connection until the client closes or dies, or the server stops and every responder
        /// thread finished.
        void serve(os::PeerWatch& peer) noexcept;

        /// Serves every Requested call-link request; a stopping server rejects them.
        void serveCallRequests(bool stopping) noexcept;

        /// Serves the call-link request of slot `index`, which N moved to the `claimed` word.
        void serveCallRequest(std::uint32_t index, std::uint32_t claimed, bool stopping) noexcept;

        /// Starts S_T for the link of `record`; false when TestHooks::beforeResponderStart refused or the thread could
        /// not start.
        bool startResponder(Responder& record) noexcept;

        /// Joins the responder threads that finished, or every one with `all`, then frees their request slots and drops
        /// their links.
        void reapResponders(bool all) noexcept;

        /// Server stop: sets STOPPING on every call link, so each S_T leaves once idle.
        void applyStopping() noexcept;

        /// Drops the closed callback links from the link table, so their mappings go. Nothing reaps a callback link
        /// on the server: it closes when its thread E ends or calls releaseCurrentThreadLink(), which the rpc API
        /// never does, or when its callback thread ends.
        void dropClosedCallbackLinks() noexcept;

        /// Hands the entries the client posted to the release ring to ServerHandler::onRelease, then frees their room
        /// and wakes a waiting poster. Returns false when the client's tail is out of range, a protocol violation after
        /// which N closes the connection, and in a fork child that onRelease made.
        bool consumeReleases() noexcept;

        /// Counts one more responder thread unless the server-wide maxResponderThreads is reached.
        bool reserveResponder() noexcept;
        void releaseResponder() noexcept;

        /// The next link serial of the server instance, or 0 once every one was used.
        std::uint32_t takeLinkSerial() noexcept;

        /// N's close path, up to the finish ring.
        void closeOnWatcher(ForkGuardedToken& token, os::PeerWatch& peer, bool connected) noexcept;

        bool abandoned() const noexcept;

        std::shared_ptr<ServerShared> shared_;

        /// Locked only to tell the accept thread that N finished.
        std::weak_ptr<ServerCore> core_;

        /// Returned by ServerHandler::makeConnectionContext; info_.context points to it.
        std::shared_ptr<void> context_;

        /// The peer record is replaced by the client's attach record; N alone uses it afterwards.
        ConnectionInfo info_;

        /// Under mutex_.
        bool abandoned_;

        std::atomic<bool> finished_;

        /// Head of the release ring. Only N writes the shared head, so it never reads it back.
        std::uint32_t releaseHead_;

        /// Responder threads of the connection; N alone uses them.
        std::vector<std::unique_ptr<Responder>> responders_;

        /// N; started and joined by the accept thread.
        LibraryThread watcher_;
    };

    /// The client side of a connection and its watcher M. connect() creates it; M holds it while M runs.
    class ClientConnection final : public Connection
    {
      public:
        /// `server` is the server's record in the control block, for M's peer watch.
        ClientConnection(std::uint64_t serial, ControlBlock&& controlBlock, const ConnectSettings& settings,
                         std::shared_ptr<ClientHandler> handler, const ProcessRecord& server);

        /// Never joins: an unclosed connection's M holds it, so this runs once M is gone or on M itself.
        ~ClientConnection() noexcept override;

        /// Connect step 10: starts M and waits until it holds the client's liveness token and watches the
        /// server's. Throws RpcError when M cannot start or fails; the caller abandons the attach and closes.
        void startWatcher();

        /// Connect step 11: records this process and attaches, then rings N. Throws TransportError when the server
        /// gave the connection up first.
        void attach();

        /// Marks a pending attach Abandoned and rings N, for a connect that fails after the control block opened.
        void abandonAttach() noexcept;

        /// closeConnection().
        void close() noexcept;

        bool isOpen() const noexcept;
        ClientStats stats() const noexcept;
        void setContext(void* context) noexcept;
        void* context() const noexcept;
        ClientHandler* handler() const noexcept;

        /// setCallbacksReady(): from now on the server's threads may create callback links.
        void setCallbacksReady() noexcept;

        /// postRelease().
        void postRelease(const ReleaseEntry& entry);

        /// The client's handler; a client without one answers requests with a failure.
        void dispatch(IncomingRequest& request) override;

        ConnectionInfo info() const noexcept override;
        std::uint32_t dispatchConnectionId() const noexcept override;
        void countFailedDispatch() noexcept override;

        /// T's call link: requested from N through the relay within the handshake timeout, opened, validated and
        /// attached.
        std::shared_ptr<Link> openThreadLink() override;

      private:
        /// M's record of a callback thread D_E and the callback-link request it answers.
        struct CallbackResponder;

        /// Body of M.
        void runWatcher(std::promise<void>& ready) noexcept;

        /// Watches the server until close() stops M (returns true) or the server closed, died or cannot be watched
        /// (returns false).
        bool watchServer(os::PeerWatch& peer) noexcept;

        /// Serves every Requested callback-link request.
        void serveCallbackRequests() noexcept;

        /// Serves the callback-link request of slot `index`, which M moved to the `claimed` word: starts a callback
        /// thread for it, or rejects it.
        void serveCallbackRequest(std::uint32_t index, std::uint32_t claimed) noexcept;

        /// Body of the callback thread of `record`: opens, attaches and serves the link the server announced.
        void runCallbackResponder(CallbackResponder& record) noexcept;

        /// Joins the callback threads that finished and frees their request slots.
        void reapCallbackResponders() noexcept;

        /// Part of close(): joins every callback thread but the calling one, which it detaches.
        void joinCallbackResponders() noexcept;

        /// M's close path when the server is gone.
        void breakConnection() noexcept;

        /// Stops M and joins it, also when it already ended on its own.
        void stopWatcher() noexcept;

        /// Whether the calling thread is this connection's M or one of its callback threads.
        bool onOwnThread() const noexcept;

        /// Owns the string that settings_.access.windowsSecurityDescriptor points to; M uses it for its token.
        std::string securityDescriptor_;

        ConnectSettings settings_;
        std::shared_ptr<ClientHandler> handler_;
        ProcessRecord server_;
        std::atomic<void*> context_;

        /// M; started by startWatcher(), joined by close().
        LibraryThread watcher_;

        std::atomic<bool> stopWatcher_;

        /// Callback threads that M started and nobody joined yet, under mutex_. M adds and reaps them; close() takes
        /// the rest once M is stopped. A callback thread keeps its own record, so the record outlives a close() that
        /// the thread itself runs.
        std::vector<std::shared_ptr<CallbackResponder>> callbackResponders_;

        /// Library threads started and not yet joined: M and the callback threads.
        std::atomic<std::uint32_t> libraryThreads_;

        /// Callback threads started and not yet joined.
        std::atomic<std::uint32_t> responderThreads_;

        /// Serializes the posters of the release ring; held across the wait for room.
        thread::LocalMutex postMutex_;

        /// Tail of the release ring, under postMutex_. Only this process writes the shared tail, so it never reads it
        /// back.
        std::uint32_t releaseTail_;
    };

    /// A running server: the accept thread, the listener it owns and the connections it accepted. Created by
    /// startServer() only; the accept thread holds the core until it returns.
    class ServerCore final : public std::enable_shared_from_this<ServerCore>
    {
      public:
        explicit ServerCore(std::shared_ptr<ServerShared> shared);

        /// Never joins: the accept thread holds the core, so this runs once it returned or on it.
        ~ServerCore() noexcept;

        ServerCore(const ServerCore&) = delete;
        ServerCore& operator=(const ServerCore&) = delete;
        ServerCore(ServerCore&&) = delete;
        ServerCore& operator=(ServerCore&&) = delete;

        /// Starts the accept thread and waits until it published the listener or failed; rethrows its failure.
        void start();

        /// requestServerStop().
        void requestStop() noexcept;

        /// joinServer().
        void join();

        /// releaseServer().
        static void release(std::shared_ptr<ServerCore>&& core) noexcept;

        ServerStats stats() const noexcept;
        std::shared_ptr<void> firstConnectionContext() noexcept;
        std::uint64_t serial() const noexcept;

        /// N, at the end of its close path: wakes the accept thread, which joins N.
        void watcherFinished() noexcept;

      private:
        enum class JoinState : std::uint8_t
        {
            Running,
            Joining,
            Joined,
            Detached
        };

        /// Body of the accept thread.
        void runAccept(std::promise<void>& ready) noexcept;

        /// Last step of the accept thread: tells join() that it ended, which it cannot learn from a detached thread.
        void markAcceptEnded() noexcept;

        /// The accept loop, until the stopped server tore the listener down.
        void acceptLoop() noexcept;

        /// Serves the connect request of listener slot `index`.
        void serveSlot(std::uint32_t index) noexcept;

        /// Takes the connections whose N finished out of connections_ and joins their watchers.
        void reapFinishedWatchers() noexcept;

        /// Broken doorbell: waits on changed_ until some N finished or no connection is left.
        void waitForFinishedWatcher() noexcept;

        /// Whether the calling thread is one of this server's library threads.
        bool onOwnThread() const noexcept;

        /// Whether this process is a fork child of the one that started the server: none of its threads runs here, and
        /// its mutexes may stay locked by threads that do not exist.
        bool inForkChild() const noexcept;

        const std::uint64_t forkGeneration_;
        std::shared_ptr<ServerShared> shared_;

        /// Created by the accept thread before start() returns; the mapping and the word handles stay until the
        /// core is destroyed, so requestStop() can ring the doorbell after the teardown.
        std::unique_ptr<ListenerOwner> listener_;

        /// Guards connections_, joinState_, acceptEnded_ and failureReported_. Only the accept thread changes
        /// connections_, so it reads it without the mutex.
        mutable thread::LocalMutex mutex_;

        /// Signalled when the join state changes, when an N finished and when the accept thread ended.
        std::condition_variable_any changed_;

        std::vector<std::shared_ptr<ServerConnection>> connections_;
        LibraryThread acceptThread_;
        JoinState joinState_;

        /// The accept thread tore the listener down and is about to return.
        bool acceptEnded_;

        bool failureReported_;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
