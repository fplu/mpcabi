// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Seam between the transport core and the rpc API built on it: plain types, the handler interfaces and the
/// functions that start, connect, close and stop.
///
/// A fork child below is a process forked, without exec, from the one that started the server or connected. None of the
/// library threads runs there, so the server and connections it inherited fail or do nothing. A handler or
/// ThreadOptions hook that forks returns in the child too, where the library thread that ran it then ends without
/// touching the parent's objects.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/detail/stack.hpp>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    class Connection;
    class ClientConnection;
    class ServerConnection;
    class ServerCore;
    class Link;

    // Defined in settings.hpp, which includes the public options and so the callback headers that include this one.
    struct ServerSettings;
    struct ConnectSettings;
    struct ServerStats;
    struct ClientStats;

    /// Bytes of the error text of a Failure reply, terminator included (MessageHeader::errorText).
    constexpr std::uint32_t ErrorTextBytes = 256U;

    /// Request flag: the reply carries the request's arguments back as the handler left them (copy-back).
    constexpr std::uint32_t MessageCopyBack = 1U;

    /// Every flag a request may carry.
    constexpr std::uint32_t MessageKnownFlags = MessageCopyBack;

    /// The timeout of a call that waits for its reply without a time limit.
    constexpr std::chrono::milliseconds NoTimeout = (std::chrono::milliseconds::max)();

    /// Identity of a process as the shared objects record it: os::ProcessIdentity with fixed-width fields. A field is
    /// 0 when the recording process did not know it.
    struct ProcessRecord final
    {
        std::uint64_t processId;
        std::uint64_t pidNamespace;
        std::uint64_t startToken;
    };

    /// Kind of a message on a link.
    enum class MessageKind : std::uint32_t
    {
        FunctionCall = 1U,
        CallbackCall = 2U,
        Return = 3U,
        Failure = 4U
    };

    /// Why a Failure reply carries no result.
    enum class FailureCode : std::uint32_t
    {
        None = 0U,

        /// The handler threw a std::exception; the error text holds its what().
        Exception = 1U,

        /// The handler threw something that is not a std::exception.
        UnknownException = 2U,

        /// The server is stopping; the request was not dispatched.
        Stopping = 3U,

        /// The request was deeper than the receiver's MPCABI_MAX_FRAME_DEPTH; it was not dispatched.
        DepthExceeded = 4U,

        /// The signature fingerprints of caller and callee differ; the request was not dispatched.
        SignatureMismatch = 5U,

        /// The server binds no function of the requested name; the request was not dispatched.
        NotBound = 6U,

        /// The registration of the requested callback was released; the request was not dispatched.
        Released = 7U
    };

    /// One pointer copy of a callback invocation as a message carries it: `byteCount` bytes at `stackOffset` of the
    /// arguments stand for the memory at `remoteAddress` in the calling process.
    struct WirePointerCopy final
    {
        std::uint64_t remoteAddress;
        std::uint32_t stackOffset;
        std::uint32_t byteCount;
    };

    /// One entry of a control block's release ring, posted by the client and consumed by the server watcher. The rpc
    /// API gives the fields their meaning; the transport moves entries as they are.
    struct alignas(32) ReleaseEntry final
    {
        std::uint32_t kind;
        std::uint32_t reserved;
        std::uint64_t first;
        std::uint64_t second;
        std::uint64_t third;
    };

    /// Entries of the release ring.
    constexpr std::uint32_t ReleaseCapacity = 256U;
    static_assert((ReleaseCapacity & (ReleaseCapacity - 1U)) == 0U, "the release ring capacity is a power of two");

    /// Stacks of one request and its reply, each with the connection's stack size.
    struct CallStacks final
    {
        explicit CallStacks(const std::size_t stackBytes)
            : arguments{stackBytes}, returnedArguments{stackBytes}, result{stackBytes}
        {
        }

        SharedStack arguments;

        /// Arguments the peer sent back (MessageCopyBack).
        SharedStack returnedArguments;

        SharedStack result;
    };

    /// What a handler learns about the connection it serves.
    struct ConnectionInfo final
    {
        /// Id the server gave the connection; it names the control block and is never reused under one nonce.
        std::uint32_t connectionId;

        /// Process-unique serial of this side's connection object (nextConnectionSerial()).
        std::uint64_t serial;

        /// The peer process as it recorded itself in the shared objects; not verified.
        ProcessRecord peer;

        /// Connection context: what ServerHandler::makeConnectionContext returned (server), or what
        /// setClientContext set (client).
        void* context;
    };

    /// A request as call() sends it. The strings are copied into the message.
    struct RequestHead final
    {
        /// FunctionCall or CallbackCall.
        MessageKind kind;

        /// Shorter than MPCABI_MAX_FUNCTION_NAME_BYTES; null sends an empty name.
        const char* functionName;

        /// Shorter than MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES; null sends an empty name.
        const char* callbackTypeName;

        std::uint64_t callbackObjectId;

        /// Signature fingerprint; 0 when not checked.
        std::uint64_t fingerprint;

        /// `pointerCopyCount` entries, at most MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT, each inside the stack.
        const WirePointerCopy* pointerCopies;
        std::uint32_t pointerCopyCount;

        /// MessageCopyBack or 0.
        std::uint32_t flags;
    };

    /// A received request as a handler sees it: a validated copy of the message header, local to the receiving
    /// thread. The pointers stay valid until the handler returns.
    struct RequestView final
    {
        MessageKind kind;

        /// Nesting level on the link; 1 for a top-level request.
        std::uint32_t depth;

        const char* functionName;
        const char* callbackTypeName;
        std::uint64_t callbackObjectId;
        std::uint64_t fingerprint;
        const WirePointerCopy* pointerCopies;
        std::uint32_t pointerCopyCount;
        std::uint32_t flags;
    };

    /// What a handler gets for one request. Valid until the handler returns.
    struct IncomingRequest final
    {
        const RequestView& request;

        /// The request's arguments. With MessageCopyBack, the reply carries them back as the handler left them.
        SharedStack& arguments;

        /// Empty when the handler starts; what it leaves here is the reply's return value.
        SharedStack& result;

        const ConnectionInfo& connection;

        /// The connection the request came on. The callback stubs keep a ServerConnection through
        /// shared_from_this() to call the client later from any thread.
        Connection& core;
    };

    /// The stacks of one request of the calling thread (acquireCallStacks()). It must stay on the thread that acquired
    /// it and goes before that thread ends. While it lives, the thread's cache keeps its stacks.
    class MPCABI_API CallStacksLease final
    {
      public:
        /// A lease without stacks.
        CallStacksLease() noexcept;

        ~CallStacksLease() noexcept;

        CallStacksLease(const CallStacksLease&) = delete;
        CallStacksLease& operator=(const CallStacksLease&) = delete;
        CallStacksLease(CallStacksLease&& other) noexcept;

        /// Gives back the stacks this lease held, then takes `other`'s.
        CallStacksLease& operator=(CallStacksLease&& other) noexcept;

        /// The leased stacks; only for a lease that holds some.
        CallStacks& stacks() noexcept;

      private:
        friend struct CallStacksLeaseAccess;

        /// Lease of `stacks`. `owned`: a temporary set that the lease frees, because the cached set of the same
        /// connection and depth was leased already.
        CallStacksLease(CallStacks* stacks, bool owned) noexcept;

        void release() noexcept;

        CallStacks* stacks_;
        bool owned_;
    };

    // C4275: the C++ API needs the compiler and runtime library mpcabi was built with, so the base class is the same in
    // every module.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4275)
#endif
    /// Thrown by a handler to choose the failure code of its reply, for example SignatureMismatch. Any other exception
    /// of a handler gives FailureCode::Exception, or UnknownException when it is not a std::exception.
    class MPCABI_API DispatchFailure final : public std::exception
    {
      public:
        /// `text` is copied, cut at ErrorTextBytes - 1 bytes; null gives an empty text.
        DispatchFailure(FailureCode code, const char* text) noexcept;

        FailureCode code() const noexcept;
        const char* what() const noexcept override;

      private:
        FailureCode code_;
        char text_[ErrorTextBytes];
    };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    /// What a server tells the transport; rpc::Server implements it.
    ///
    /// The hooks run on library threads. onConnect, onDisconnect and onRelease run on the connection's watcher N, which
    /// relays link-request outcomes for the connection: they must not call into mpcabi, and a call from them raises
    /// RpcError at once.
    class ServerHandler
    {
      public:
        virtual ~ServerHandler() = default;

        /// Accept thread, before the connection is published to the client: returns the connection's context, held
        /// until the connection is gone. A throw refuses the connection; the client gets RpcError RuntimeError.
        virtual std::shared_ptr<void> makeConnectionContext(const ConnectionInfo& /*connection*/)
        {
            return nullptr;
        }

        /// N, once the client attached.
        virtual void onConnect(const ConnectionInfo& /*connection*/) noexcept {}

        /// N, in its close path, after onConnect ran: the client closed or died, or the server stops. It runs once the
        /// connection's last dispatch returned; a request that arrives later is refused with Failure(Stopping).
        virtual void onDisconnect(const ConnectionInfo& /*connection*/) noexcept {}

        /// N, for each entry the client posted to the release ring, in posting order. Entries still in the ring when
        /// the connection closes are dropped.
        virtual void onRelease(const ConnectionInfo& /*connection*/, const ReleaseEntry& /*entry*/) noexcept {}

        /// Runs one request of the client: on the server thread S_T that the client thread's link pairs with, or on
        /// a server thread that receives a nested request while it waits for the client (an S_T, or a thread E that
        /// calls the client on its callback link). Several threads dispatch at once. It reads request.arguments and
        /// writes request.result; a throw becomes a Failure reply (DispatchFailure chooses its code). Its captures
        /// must be gone when it returns: the reply is sent right after.
        virtual void dispatch(IncomingRequest& request) = 0;
    };

    /// What a client tells the transport.
    class ClientHandler
    {
      public:
        virtual ~ClientHandler() = default;

        /// Runs one request of the server: on the client thread T that receives it as a nested request while it
        /// waits for its own call, or on the callback thread D_E that the client's watcher started for a server
        /// thread E's callback link. Several threads dispatch at once; the same rules as ServerHandler::dispatch apply.
        virtual void dispatch(IncomingRequest& request) = 0;
    };

    /// Starts a server on `endpoint`: validates the endpoint (RpcError InvalidName) and `settings` (RpcError
    /// InvalidArgument), then starts the accept thread, which starts or takes over the listener and holds its owner
    /// token, and returns once the listener is published. Throws RpcError OsError when the endpoint is in use by a
    /// live server or its object is unusable or cannot be created, and RpcError Exhausted when the thread cannot start.
    /// The server keeps a copy of the security descriptor string. Release the returned core with releaseServer().
    MPCABI_API std::shared_ptr<ServerCore> startServer(const char* endpoint, const ServerSettings& settings,
                                                       std::shared_ptr<ServerHandler> handler);

    /// Asks the server to stop: no new connections, and each connection closes. Never blocks; callable from any thread,
    /// including the server's own. Does nothing in a fork child.
    MPCABI_API void requestServerStop(ServerCore& server) noexcept;

    /// Waits until the server stopped and its accept thread ended. Idempotent: later and concurrent callers wait
    /// for the first. The first caller to return rethrows a failure the accept thread recorded. Throws RpcError
    /// RuntimeError on one of the server's own threads, and TransportError Closed in a fork child. On Windows, in a
    /// thread_local destructor it waits forever when a client connects or opens a call link meanwhile: the thread
    /// that would serve it cannot start under the loader lock.
    MPCABI_API void joinServer(ServerCore& server);

    /// requestServerStop(), then joinServer() (its errors are dropped) and the reference dropped. On one of the
    /// server's own threads it detaches the accept thread instead of joining it; that thread holds the core until it
    /// returns. In a fork child it only drops the reference.
    MPCABI_API void releaseServer(std::shared_ptr<ServerCore>&& server) noexcept;

    /// All 0 in a fork child.
    MPCABI_API ServerStats serverStats(const ServerCore& server) noexcept;

    /// Context of the first connection whose watcher has not finished, or null; null in a fork child.
    MPCABI_API std::shared_ptr<void> firstConnectionContext(ServerCore& server) noexcept;

    /// Connects to the server of `endpoint`: waits for its listener up to the handshake timeout, claims a connect slot,
    /// opens and validates the control block, starts the client watcher M and attaches. Throws RpcError InvalidName or
    /// InvalidArgument for invalid input, RpcError Exhausted at once when every listener slot is busy (callers may
    /// retry), TransportError Timeout when no listener answered in time, TransportError ProtocolMismatch when the peers
    /// do not match (the message names the option), TransportError Closed when the server stops before it accepted the
    /// connection, and the mapped exception of any other refusal. A stop that comes while the client attaches gives
    /// TransportError Timeout, or RpcError OsError when the server already removed the connection's objects (control
    /// block, wait words or liveness token). `settings.access.windowsSecurityDescriptor` is used only before connect
    /// returns. `handler` may be null while the client registers no callbacks.
    MPCABI_API std::shared_ptr<ClientConnection> connect(const char* endpoint, const ConnectSettings& settings,
                                                         std::shared_ptr<ClientHandler> handler);

    /// Sets the context that requests dispatched on this connection see (currentContext()).
    MPCABI_API void setClientContext(ClientConnection& connection, void* context) noexcept;

    /// Closes the connection: publishes the close to the server, fails the calls blocked on its links with
    /// TransportError Closed, stops and joins the client watcher, and joins the callback threads once their handlers
    /// returned; a callback thread that closes its own connection ends on its own. Idempotent and thread-safe; a second
    /// caller waits until the first finished, except on the connection's own threads. Call it before dropping the
    /// connection: the watcher keeps an unclosed connection alive until the server goes. Does nothing in a fork child.
    /// On Windows, in a thread_local destructor it waits forever when the server opens a callback link meanwhile: the
    /// callback thread cannot start under the loader lock.
    MPCABI_API void closeConnection(ClientConnection& connection) noexcept;

    /// Whether calls may start on the connection: false once it closes, once the server closed or died, and in a fork
    /// child.
    MPCABI_API bool isOpen(const ClientConnection& connection) noexcept;

    /// All 0 in a fork child.
    MPCABI_API ClientStats clientStats(const ClientConnection& connection) noexcept;

    MPCABI_API Connection& asConnection(ClientConnection& connection) noexcept;

    /// Stack size of every link of the connection, as the server set it: a multiple of 64.
    MPCABI_API std::size_t negotiatedStackBytes(const Connection& connection) noexcept;

    /// Leases the stacks of the calling thread's next request on `connection`: cached per connection and nesting
    /// depth, with the connection's stack size, all three empty. A steady-state call allocates nothing; a second lease
    /// of the same connection and depth gets a temporary set. Throws RpcError RuntimeError on an exiting thread,
    /// RpcError Exhausted when memory runs out, and TransportError Closed in a fork child.
    MPCABI_API CallStacksLease acquireCallStacks(Connection& connection);

    /// Sends a request on `connection` and waits for its reply, at most `timeout` from the send unless it is NoTimeout:
    /// the wait ends early only when the connection closes or the peer dies. The request goes on the link of the
    /// innermost request this thread is dispatching for the connection (nested), or else on the thread's own link,
    /// which the first call of the thread creates within the handshake timeout: a call link on a client connection, a
    /// callback link on a server connection. Requests the peer sends while it serves this one run on this thread,
    /// through the connection's handler, before the reply comes. `arguments` and the stacks of `reply` hold the
    /// connection's stack size (negotiatedStackBytes()); `arguments` travels as the request's region A. The reply's
    /// return value lands in reply.result and, with MessageCopyBack, the arguments as the peer left them in
    /// reply.returnedArguments.
    ///
    /// Throws, without sending anything: RpcError InvalidArgument for an invalid request or stacks of another size,
    /// RpcError RuntimeError on an exiting thread or a watcher thread, or on a server connection whose client
    /// registered no callbacks, RpcError Exhausted beyond MPCABI_MAX_FRAME_DEPTH, TransportError Closed on a closed
    /// connection or one created before fork, and the exception of a failed link creation (TransportError Timeout, or
    /// the mapped exception of the refusal, for example RpcError Exhausted naming the link or responder limit or the
    /// thread start). After sending: RemoteError when the peer's handler threw (code Remote) or refused the depth (code
    /// Exhausted), RpcError ProtocolMismatch when the peer reported a signature mismatch, RpcError InvalidName when it
    /// binds no such function, TransportError Closed when the connection closed ("outcome unknown"), the server stops
    /// or the callback was released, TransportError ProtocolMismatch when the peer broke the protocol, which closes the
    /// link.
    ///
    /// Returns true once the reply arrived, and false, after closing the link, when `timeout` passed first. A reply
    /// already in the mailbox then still counts; a nested request is not served once `timeout` passed, and a handler
    /// that runs on this thread is never cut short.
    MPCABI_API bool call(Connection& connection, const RequestHead& head, SharedStack& arguments, CallStacks& reply,
                         std::chrono::milliseconds timeout = NoTimeout);

    /// Context of the innermost request the calling thread dispatches, else the one setContextOverride() set.
    MPCABI_API void* currentContext() noexcept;

    /// Sets the context that currentContext() returns on this thread while it dispatches no request. It is kept apart
    /// from ThreadState, so setting it never allocates.
    MPCABI_API void setContextOverride(void* context) noexcept;

    /// Returns the context last set by setContextOverride() on this thread, or null.
    MPCABI_API void* contextOverride() noexcept;

    /// Arguments of the innermost request the calling thread dispatches, or null.
    MPCABI_API SharedStack* currentArguments() noexcept;

    /// rpc::currentConnection(): id of the connection of the innermost request that the calling thread dispatches for
    /// a server; 0 when it dispatches none.
    MPCABI_API std::uint32_t currentConnectionId() noexcept;

    /// Connection of the innermost request the calling thread dispatches, or null.
    MPCABI_API Connection* currentDispatchConnection() noexcept;

    /// Closes the calling thread's own link of `connection` and forgets it with its unused stacks, so the thread of
    /// the peer paired with it ends; the thread's next call creates a new link. Call it while no call of this thread
    /// on the connection is in progress: such a call would fail with TransportError Closed.
    MPCABI_API void releaseCurrentThreadLink(Connection& connection) noexcept;

    /// Posts `entry` to the connection's release ring, whose entries the server's watcher hands to
    /// ServerHandler::onRelease. Waits while the ring is full, without a deadline, until the server took entries out or
    /// the connection closes. Throws TransportError Closed when the connection is closed, broken or created before
    /// fork, also when it closes during the wait; TransportError ProtocolMismatch when the server moved the ring's head
    /// out of range, after closing the connection; RpcError OsError when the wait fails.
    MPCABI_API void postRelease(ClientConnection& connection, const ReleaseEntry& entry);

    /// Lets the server's threads create callback links to this client; until then they fail at once with RpcError
    /// RuntimeError. Nested requests of a server thread that serves a call of this client need no such permission. It
    /// cannot be withdrawn (the rpc API sets it at the first callback registration).
    MPCABI_API void setCallbacksReady(ClientConnection& connection) noexcept;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
