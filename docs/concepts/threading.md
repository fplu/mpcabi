# Threading

## Thread map

| What | Runs on |
|---|---|
| A call of client thread T | S_T, the server thread of T's link on that connection, the same for each call of T while the link lives |
| A callback that the server makes while it serves a call of T | T, which waits in that call |
| A call to the same server, through the same `Client`, from that callback's handler | the server thread that waits for the handler |
| A callback that server thread E makes outside a call of that client | D_E, the client thread of E's callback link, in the order E made them |
| A call to the same server, through the same `Client`, from that callback's handler | E, which waits for the handler |
| `onConnect`, `onDisconnect`, `onCallbackReleased` | N, the connection's watcher in the server |

One rule makes the map: a thread that waits for a reply runs, on itself, the requests that nest in its call, and every
other request goes to the thread at the other end of a link. Different client threads therefore run server functions at
once, and the handlers that different server threads call run at once on different client threads.

## Library threads

| Thread | Name | One per | Does |
|---|---|---|---|
| Accept thread | `mpcabi-acc` | `Server` | answers connects, ends the connections at a stop |
| Watcher N | `mpcabi-n` | connection, in the server | serves link requests and releases, watches the client, runs the hooks |
| Server thread S_T | `mpcabi-s` | call link | runs the calls of one client thread |
| Watcher M | `mpcabi-m` | `Client` | serves link requests, watches the server |
| Callback thread D_E | `mpcabi-cb` | callback link | runs the callbacks of one server thread |

The userfaultfd backend adds one service thread per process ([fault mapping](fault-mapping.md)). On POSIX, library
threads block every signal except SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP and SIGSYS, so asynchronous signals reach
the program's own threads. `ServerOptions::threadOptions` sets the stack size and the start and exit hooks of the
server's threads, `ConnectOptions::threadOptions` those of the client's.

A watcher relays the outcomes that the setup of a link waits for, so it cannot wait for a call itself: a call made on a
watcher, from a hook for example, or on the accept thread fails with `RpcError` (`RuntimeError`). While a hook runs, the
new links of its connection wait.

## Re-entrancy per connection

A request nests in a waiting call only through the connection of that call. A handler that calls the server through
another `Client` reaches another server thread, which can wait for what the waiting server function holds
([sharp bit 10](../sharp-bits.md#10-a-handler-that-calls-the-server-through-another-client-can-deadlock)). Nesting across
servers works: a handler of server B's callback that calls server A, while its thread waits in an outer call to A, nests
in that call. A call nested deeper than `MPCABI_MAX_FRAME_DEPTH`, 64 by default, fails with `RpcError` (`Exhausted`)
before it is sent.

## Links, lifetime and limit

A thread's first call on a connection sets up its link: it posts a request in the control block, the server's watcher
creates the link and starts its server thread, and the thread opens the link, all within
`ConnectOptions::handshakeTimeout`. The link and its server thread last until the thread exits or calls
`Client::releaseCurrentThread()`, or the connection closes. A server thread keeps its callback links until it exits or
their connections close; no call releases them.

`ServerOptions::maxLinksPerConnection` (256) bounds the links of each direction, and a link counts until the other side
ended its thread. One link more fails the first call of a client thread with `RpcError` (`Exhausted`), and makes a
server thread's callback return the policy value with that error. `ServerOptions::maxResponderThreads` (4096) bounds the
server threads of all connections. At the defaults, their call links can take about 1 GiB of shared memory
([memory per link](../reference/limits.md#memory-per-link)).

## Callbacks

The stubs of a callback type serve every connection of every `Server` in the process. A released stub goes to a new
registration only once the server's release hook returned and every stub of the type was used, oldest released first
([sharp bit 9](../sharp-bits.md#9-kept-pointers-can-reach-another-connection)). Unregistering waits until the
handler's calls on other threads returned; inside the handler it returns at once, and the handler is destroyed when that
call returns. Unregistrations reach the server through a queue of 256 entries per connection, and wait while it is full.

## Timeouts

By default a call has no time limit, as a local call has none: only the peer's death or the connection's close ends a
wait early, and a peer that hangs while it lives is never noticed. `Client::get<T>(name, timeout)` gives the calls
through its pointer a timeout, which counts from the moment a call sends its request; a thread's first call sets up its
link before, within `ConnectOptions::handshakeTimeout`. A call that waits longer fails with `TransportError` (`Timeout`)
and closes its `Client`, as `close()` does, while the server function runs on
([sharp bit 4](../sharp-bits.md#4-a-call-waits-without-a-timeout)). That close waits for the handlers that run on the
callback threads, so a thread that holds a lock such a handler takes must not make the call
([sharp bit 12](../sharp-bits.md#12-close-clients-and-destroy-servers-outside-dllmain-dll-static-destructors-and-handler-locks)).

A timeout closes the whole connection because a call cannot be taken back. The server function may still change the
server's state or hold what other calls need, and its reply would arrive on a link that has moved on. Closing fails
every call of the `Client` at once, and a new `Client` starts from a known state.

The waiting thread checks the timeout only while it waits. A callback handler that runs on it is never cut short: the
call fails once the handler returned, and runs no callback that comes after the timeout. A reply that came by then still
counts.

## Liveness

Each side's watcher holds a liveness token for the life of the connection and watches the other side's. On Windows the
token is a mutex that its thread owns, which Windows releases as abandoned when the process dies: the other watcher
wakes at once. On Linux it is a lock on a byte of the control block's file, which the other watcher checks every
`livenessPeriod` (1 s) of its options: a death shows within one period. The lock, not the process id, tells, so a zombie
or a reused process id never counts as alive. A watcher that sees the death closes every link of the connection, and
waiting calls fail with `TransportError` (`Closed`). The accept thread frees the listener slots of clients that died
while connecting, probing their tokens once per `livenessPeriod` while a slot is held.

## Close and stop

`Client::close()`, which the destructor calls, never waits for calls in progress: they fail at once with
`TransportError` (`Closed`), and their server functions run on. It waits for the connection's threads, a callback thread
once its handler returned, but never for the callback thread that calls it. A second caller waits for the first. Inside
a handler that runs nested on a calling thread, `close()` ends the call that waits for the handler.

`Server::requestStop()` returns at once, on any thread. The server accepts no connection; calls in progress finish and
reply, and the requests nested in them are still served; later calls fail with `TransportError` (`Closed`). A connection
closes once its server threads finished, so a server function that never returns keeps its server running. `run()`
returns once every connection closed and its `onDisconnect` returned. `~Server` stops the server and waits as `run()`
does, except on the server's own threads, where it only stops it: calls in progress keep what they use alive. A server
function that runs on a thread of the program, nested in a callback that this thread made, never returns from `~Server`
or `run()`.

A thread's links close when it exits, from a `thread_local` destructor that mpcabi sets up at the thread's first call
into it. `thread_local` objects that the thread constructed before that are destroyed after it, as are, with mpcabi as a
Windows DLL, all of the executable's. A call from their destructors throws `RpcError` (`RuntimeError`)
`thread is exiting`, while closing a `Client` and destroying a `Server` still work there. On Windows, a `thread_local`
destructor that closes a `Client` waits forever when the server opens a link to it meanwhile, and one that stops a
`Server`, when a client connects or calls for the first time meanwhile: the loader lock that Windows holds there keeps a
new thread from starting. mpcabi's process-wide state outlives static destructors, so a `Client` at namespace scope of
an executable closes after `main()` returns.

## fork

A child that `fork()` made without exec cannot use the connections and servers of its parent: a handler that fork runs
in the child marks them unusable, and the child closes its copies of the parent's liveness tokens without releasing the
parent's locks ([sharp bit 13](../sharp-bits.md#13-fork-without-exec-while-connected-is-not-supported)). A library
thread whose start hook forks runs only its exit hook in the child.
