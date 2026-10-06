# Architecture

`mpcabi` is a multiplatform copyless interprocess C ABI wrapper split into small layers.

- `mpcabi::os`: shared memory, virtual-address windows, manual-reset events, and low-level errors.
- `mpcabi::thread`: TLS, process-shared mutexes, process-shared condition variables, and process-shared events.
- `mpcabi::rpc`: typed serialization, function dispatch, frame model, callback stub materialization, accepting, and reentrant waiting.
- `mpcabi::heap`: shared copyless heap, C heap ABI, and C++17 allocator facade.

A public endpoint is a listener control plane. The listener uses shared memory to accept clients. Each accepted client receives a unique session endpoint and a dedicated bidirectional shared-memory channel.

Each session channel contains two bounded queues: client-to-server and server-to-client. The server selects the queue capacity and logical per-call stack size when it constructs the listener. Accepted clients read those values from the server-owned listener handshake and then open the dedicated server-owned session channel with the advertised settings. The client connect API intentionally does not expose stack or queue sizing knobs because those dimensions describe shared-memory objects owned by the server.

Established session traffic uses blocking exactly-once queue operations. `SharedChannel::send()` waits while its outbound queue is full, and `SharedChannel::receive()` waits while its inbound queue is empty. This is intentional: queue capacity is the backpressure mechanism, and a valid remote call may take an unbounded amount of time while user code or nested callbacks run. Timed waits are used for listener/session initialization handshakes only. A timed established-session send/receive would need an explicit closed/broken-channel state, cancellation rules, and wakeup semantics to avoid ambiguous message ownership.

Handshake waits use `mpcabi::HandshakeTimeout`, a monotonic deadline-based setup budget. The timeout covers listener/client rendezvous, listener slot allocation, accept completion, and channel initialization, but not established RPC messages. Repeated notifications or spurious condition-variable wakes must not restart the budget. On POSIX platforms that support condition-variable clocks, process-shared condition-variable timed waits are configured against `CLOCK_MONOTONIC` so wall-clock adjustments do not lengthen or shorten setup deadlines.

Listener shutdown is an explicit lifecycle transition, not a timeout. `Listener::requestStop()` marks pending client slots closed and wakes both the listener accept loop and clients waiting for accept completion, so known shutdown fails deterministically instead of waiting for the handshake timeout.

The server starts its accept loop in a background thread by default and creates one `ServerSessionThread` per accepted client. The session thread owns the server-side runtime for that client and is stopped through RAII when the server shuts down.

A distributed call is represented as a conversation and a tree of frames. A waiting thread may dispatch only frames belonging to the same conversation and causally nested below the frame being waited on.


## Resource ownership

The server owns listener and session transport shared-memory objects. Clients only open those objects during initialization. Transport objects are ephemeral and tied to the server process lifetime; server-owned shared heap objects are a separate resource and must outlive any remote pointer handed to clients.


## Synchronization failure model

POSIX process-shared mutexes are configured with priority inheritance when the platform supports it, but they are intentionally not configured as robust mutexes. If a process dies while holding a process-shared mutex, mpcabi does not attempt owner-death recovery; the affected endpoint or heap should be treated as failed and recreated by the supervising process.
