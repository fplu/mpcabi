# mpcabi 0.18 redesign — implementation spec (v3)

v3 folds in the three-lens critique (critique.md) and every user decision (decisions-and-open-issues.md).
Where this spec and an older note disagree, this spec wins.

## 0. Decisions

D1  Compile-time limits with larger defaults, configured once per mpcabi build (section 10).
D2  Shared memory per link sized from the negotiated stack size; only used bytes are copied.
D3  `get<T>()` never lets two bindings share a trampoline.
D4  No polling anywhere, including setup and handshakes. Only liveness probes on Linux tick on a period.
D5  One thread <-> one thread: each client thread that calls a connection gets one dedicated server thread; each
    server thread that fires callbacks outside a call from that client gets one dedicated client thread.
D6  Callbacks can be kept by the server and fired later from any thread.
D7  Shared libraries are a supported target: per-process state lives in compiled code.
D8  Sync primitives rewritten; SharedConditionVariable and SharedEvent are removed from the public API.
D9  Transport only: mpcabi validates its own metadata read from shared memory (snapshot first, then validate);
    it never validates user payloads, pointers or buffers. Docs say so everywhere.
D10 Public API cleanup: internals hidden, consistent naming, 0.x shims removed, [[nodiscard]], optional UseTypes,
    runtime version query.
D11 Errors at the C boundary: a noexcept function-pointer type never throws (policy value + last error);
    non-noexcept types throw. Policy customizable per signature.
D12 C API: one `mpcabi_status` enum for every function + `mpcabi_last_error_message()`.
D13 No implicit copies of any pointer (const char* included). Opt-in helpers only.
D14 Server additions: connection hooks, per-call signature fingerprint, connect waits for the server, object
    permissions (Windows namespace, POSIX mode).
D15 Heap malloc/calloc have C semantics (nullptr + last error, never throw).
D16 Calls are synchronous: the caller blocks until the reply, running nested callbacks on its own thread; there
    is no per-call timeout; the wait ends early only when the peer dies or the connection closes.

## 1. Architecture

    client process                                          server process
    --------------                                          --------------
    Remote (handle) -> RemoteCore                           Server -> ServerConnection (one per client)
      M  = client watcher thread (always, from connect)       N = server watcher thread (one per connection)
      T  = user thread calling the server ---- call link ---- S_T = dedicated server thread for T
      D_E = dedicated client thread ------- callback link --- E   = server thread firing a callback
                         \                                   /
                          +---- connection control block ---+   (requests, releases, doorbells, liveness)
    listener: connect only (lock-free slots)

- **Listener** (one shared object per endpoint, created by the Server): connect requests only.
- **Connection control block** (one shared object per connection, created by the server at accept): negotiated
  parameters, per-direction link-request arrays, a client->server release/unregister queue, two doorbells (one
  watched by N, one by M), close flags, liveness tokens.
- **Watchers M and N** (one per connection per side): create responder threads for link requests from the peer,
  process releases, watch peer liveness and the peer's close flag, reap finished responder threads, and on peer
  death or close publish CLOSED on every mailbox of the connection. All other waits are untimed.
- **Link** (one shared object per thread pair): two single-slot mailboxes. Strict alternation: request, nested
  request..., reply. At most one message per direction in flight.

## 2. Shared objects

### 2.1 Common rules
- Every object starts with a fixed, limit-independent header: magic, object kind, protocol version (5),
  abi marker, total size, layout values needed to read the rest. The opener snapshots the header into a local
  struct, validates it, and never re-reads layout fields.
- Every 32-bit atomic in shared memory is `std::atomic<std::uint32_t>` with `static_assert(is_always_lock_free)`,
  4-byte aligned; hot words get their own 64-byte line. Strides and offsets are multiples of 64.
- Wire-relevant limits are stored as individual uint32 fields and compared one by one; a mismatch throws
  `TransportError` (ProtocolMismatch) naming the option and both values, e.g.
  "MPCABI_MAX_FUNCTION_NAME_BYTES: server 128, client 64". Local-only limits are not compared.
- Names of derived objects are built from short components, never from user strings beyond the endpoint:
  `<endpoint>.<nonce16hex>.<kind><serial>` (listener: `<endpoint>.l`). The endpoint is validated once (Server and
  connect constructors) against `MPCABI_MAX_OBJECT_NAME_BYTES`; the derived suffix budget is fixed and
  static_asserted to keep every name below NAME_MAX (255) and Windows limits. Name builders fail on overflow;
  no truncating copies remain. Kernel-object names are never stored in shared memory; both sides derive them.
- Linux: objects are `posix_fallocate`d at creation (a full /dev/shm fails creation, never SIGBUS later); the fd is
  closed right after mmap except the control block fd, which carries the liveness lock; link and control-block
  names are shm_unlink'ed as soon as the peer attached (or on abandon).
- Windows: sections are pagefile-backed and fully committed at creation (documented cost); the size is not part
  of the name; the opener validates the size from the header. Object namespace is `Local\` by default, `Global\`
  when the Server/connect option says so; security descriptor from the optional permissions option.

### 2.2 Listener
Header {magic, protocol, abi, server nonce, owner liveness token, slot count}. Slots: {state word, claimant
token, seq, request, result}. States: Free -> Claimed (client CAS) -> Requested (client release-store) ->
Creating (server CAS) -> Accepted | Rejected (server CAS; fails if the client CASed Requested -> Cancelled).
The client waits on its slot's result word; the accept thread waits on the listener doorbell (eventcount).
The accept thread reclaims Claimed/Requested/Accepted slots whose claimant is dead or older than the handshake
timeout. No mutex, no condition variable, no event, no polling. Connect fails at once with RpcError when all
slots are busy (callers may retry). On Server construction, if a listener object with this name exists and its
owner is dead, it is taken over (Linux: unlink and recreate; Windows: reinitialize in place with a new nonce);
if the owner is alive, construction fails with "endpoint in use".

### 2.3 Connection control block
Header + negotiated values {stackBytes (rounded up to 64), link stride, max links per direction,
MAX_FUNCTION_NAME_BYTES, MAX_CALLBACK_POINTER_COPY_COUNT, MAX_CALLBACK_TYPE_NAME_BYTES, error text bytes},
connection id, both process liveness tokens, clientClosed/serverClosed flags (in the doorbell words, see 3.3),
callbacksReady flag, link request arrays (one per direction, slot i == link index i, MAX_LINKS_PER_CONNECTION
entries), release queue (bounded ring of {type id, slot index} posted by the client, consumed by N).
Request slot states: Free -> Requested(seq) -> Claimed -> Done | Rejected; abandon by CAS Requested -> Abandoned.
The claimer validates the claimed payload (index in range, name components valid) before using it.

### 2.4 Link
Header {magic, protocol, kind (call/callback), connection id, link serial, stackBytes, stride, state word:
Pending -> Attached (opener CAS) | Abandoned (creator CAS on timeout/cancel; also sets CLOSED on both mailboxes)}.
Two mailboxes: {state word; MessageHeader; region A [stackBytes]; region B [stackBytes]}.
Per-link cost = 2 x (64 + header + 2 x stackBytes) rounded to 64; documented (default 64 KiB -> ~258 KiB).

### 2.5 MessageHeader
kind (FunctionCall, CallbackCall, Return, Failure), depth (nesting level on this link, checked LIFO),
function name [MAX_FUNCTION_NAME_BYTES], signature fingerprint (64-bit, D14), callback type id, callback object
id, region A {top, bottom}, region B {top, bottom}, failure code + errorText[256].
Requests use region A for arguments; replies use A for returned arguments (copy-back) and B for the return value.
Receive: after the acquire load that sees FULL, memcpy the header into a local struct, force NULs, validate
every field of the local copy (kind range, depth, extents <= stackBytes and top <= bottom, counts), then copy the
payload using only local values. User payload bytes are copied as they are; changes during the copy are the
user's problem (D9).

## 3. Mailbox protocol

### 3.1 State word bits: FULL = 1, CLOSED = 2, STOPPING = 4
- Send: write header + used extents; CAS from v (no FULL, no CLOSED) to v | FULL (acq_rel); wake(1).
  CAS sees FULL -> protocol violation (link broken). Sees CLOSED -> TransportError.
- Receive loop: v = load(acquire). FULL -> snapshot, validate, copy out, fetch_and(~FULL, release), deliver
  (FULL is delivered even when CLOSED is also set: replies drain). Else CLOSED -> TransportError. Else
  STOPPING (responder, idle) -> exit loop. Else wait(word, v). A wake that finds nothing set waits again.
- Close (any thread): fetch_or(CLOSED) on both mailboxes, wake(all). Because close changes the waited word,
  no waiter can miss it.
- Windows: one named auto-reset event per mailbox, opened once per side; wait = WaitForSingleObject on the event
  after re-checking the word; spurious returns loop. Linux: FUTEX_WAIT_BITSET (shared futex, absolute
  CLOCK_MONOTONIC deadline only for handshakes), loop on EINTR/EAGAIN; SYS_futex_time64 where needed.
- Any exception in transport code on a link endpoint marks the link broken (RAII guard sets CLOSED, wakes).

### 3.2 Waiting for a reply (D16)
A thread that sent request at depth d on link L loops on L's receive: reply at depth d -> return (Failure ->
throw RemoteError with the remote message); request at depth d+1 -> dispatch inline (nested), then continue;
anything else -> protocol violation. The wait is untimed; it ends early only through CLOSED (peer closed or
dead, set by the watcher, or local close) -> TransportError ("outcome unknown").

### 3.3 Doorbells
Monotonic 32-bit eventcounts. Writer: write the entry, release-store its state, fetch_add the doorbell, wake.
Waiter: seen = load; scan; wait(doorbell, seen). Close flags are bits in the doorbell word itself (so closing a
connection changes the word the watcher sleeps on).

## 4. Threads, routing and per-thread state

- Per-thread state is one aggregate reached through a non-inline accessor in the compiled mpcabi_rpc library
  (never a header thread_local): dispatch stack, link registry, last error, exiting flag. The thread_local is a
  trivially destructible pointer; its destructor only publishes CLOSED on the thread's links and wakes (no locks,
  no joins, no allocation, no last-error writes), then marks exiting. Later mpcabi calls on that thread throw
  RpcError("thread is exiting").
- Dispatch stack entries: {connection serial, shared_ptr<Link>, side, depth}. Every entry and every in-flight call
  pins its link with a shared_ptr.
- Routing an outgoing call or stub invocation for connection C: scan the dispatch stack from innermost to
  outermost; the first entry of C gives the link (nested request at depth+1). Otherwise use this thread's own link
  for C (registry keyed by a process-unique connection serial, never reused; entry holds a weak_ptr to the core),
  creating it on first use through the control block.
- Responder loop order per request: push entry, run handler, destroy handler captures/invocation release,
  serialize result, pop entry, send reply as the very last action.
- Library threads (accept, N, S_T, M, D_E) are created with asynchronous signals blocked (never SIGSEGV, SIGBUS,
  SIGFPE, SIGILL), named (mpcabi-acc, mpcabi-n, mpcabi-s, mpcabi-m, mpcabi-cb), with `ThreadOptions{stackBytes,
  onStart, onExit, user}` applied (option on Server and connect).
- Re-entrancy is per connection (document the cross-connection deadlock and recommend one Remote per server per
  process).

## 5. Lifecycle

### 5.1 Connect
Client: validate endpoint; wait for the listener to appear (D14) until the handshake deadline using a
SharedWaitWord-free approach: retry opening on a short exponential backoff bounded by the deadline (this is the
one place where the peer does not exist yet, so no word can be waited on; document it); claim a slot; get the
connection control block name; open it; validate; take liveness tokens; start M; mark attached. The first call
from any thread then creates its call link.

### 5.2 Link creation (both directions, same mechanism)
Initiator: allocate link index i (enforces the per-connection limit, a runtime option, default 256, error names the
option); create the link object (the server always creates; for client-initiated links the server's N creates it
on request); post request slot i; ring the peer doorbell; wait on the slot's result word with the handshake
deadline, also failing at once on peer death or close. Responder watcher claims (CAS), validates, starts the
responder thread (catching thread-creation failures -> Rejected), which opens and CASes the link Pending ->
Attached. Losing CAS sides back off; a creator that sees Attached proceeds even after its deadline.
Server-wide cap on responder threads (Server option, default 4096) -> Rejected with RpcError naming the option.

### 5.3 Liveness
- Linux: each side holds F_OFD_SETLK on its own byte of the control block fd (O_CLOEXEC) for the connection's
  life; the watcher probes the peer's byte with F_OFD_GETLK on each liveness tick (runtime option, default
  1000 ms). Additionally, when both sides report the same /proc/self/ns/pid inode, use pidfd_open + poll.
  Unaffected by zombies, pid reuse and pid namespaces.
- Windows: each side's watcher owns a named "liveness mutex" for the connection's life (created at
  connect/accept); the peer watcher waits with WaitForMultipleObjects on {doorbell event, peer liveness mutex}:
  WAIT_ABANDONED_0+1 means the peer died. No period. Works across accounts within the object's ACL.
- On peer death or peer close: the watcher publishes CLOSED on every mailbox of the connection and wakes.
  Every later call on that connection fails immediately with TransportError.
- Hung but alive peers are not detected (documented).

### 5.4 Client close (Remote::close, idempotent, thread-safe)
1. Under the core mutex set closing; new calls, registrations and link creations fail with RpcError;
   in-progress link creations are cancelled (bump + wake their words).
2. Publish clientClosed in the control block doorbell and wake: the server stops creating callback links and
   frees every stub entry of this connection (no per-callback release RPCs).
3. Stop M (M rejects unclaimed requests before exiting).
4. fetch_or CLOSED on both mailboxes of every link in the core table (links enter the table only under the mutex
   while not closing).
5. Join D threads, except the calling thread: a D thread that closes its own Remote is detached and exits after
   its handler returns.
6. Release trampolines (FIFO reuse after this point).
Destructors of RemoteCore / Link never join, never block, never take a lock a participant can hold.
Document: do not call close() while holding a lock that handlers take; not from DllMain or static destructors.

### 5.5 Server stop
`requestStop()` is non-blocking, callable from any thread including an S_T: stop accepting, set STOPPING on the
client->server mailbox of every call link, wake. Idle responders exit; a responder inside a dispatch finishes it
(nested traffic continues), sends its reply, then exits; a new top-level request after STOPPING gets
Failure("server stopping"). `run()` and `~Server` join on the owning thread; called on a library thread they throw
RpcError instead of self-joining. Server stop never drops a reply already produced.

### 5.6 Reaping
N joins finished S_T threads (moved out under the bookkeeping mutex, joined after releasing it) on every link
creation and liveness tick; the accept thread tears down connections whose client died or closed (release stub
entries, publish CLOSED, join through N). M does the same for D threads on the client.

### 5.7 fork
pthread_atfork child handler marks every connection unusable in the child (calls throw TransportError) and closes
inherited control-block fds. Fork without exec while connected is documented as unsupported.

## 6. Callbacks

- Client: `registerCallback`, `registerCallbackWithGuard` (with optional local/remote pair), `unregisterCallback`.
  The first registration sets callbacksReady. Unregister/guard reset block until no invocation of that handler is
  running on another thread; from inside the handler they return at once and the handler is destroyed after it
  returns. Unregister posts a release into the control block (no link needed). Each registration is distinct (no
  reuse by handler address).
- Server stub tables: one constant-initialized, trivially destructible (immortal) table per C++ callback type T,
  MPCABI_MAX_CALLBACK_SLOT_COUNT entries; entry i <-> CallbackStub<T, i>, a thin thunk into one per-T
  implementation. One wire name per T per process (a second name throws CallbackError at Server construction).
  `CallbackStubSet<T, N>` instantiates stubs 0..N-1; capacity is the largest N; N is the number of simultaneously
  registered callbacks of T across all connections and servers in the process (documented). Entries come from a
  FIFO free list under the table mutex; a stub call copies {shared_ptr<ServerConnection>, object id} under the
  mutex once. Exhaustion throws CallbackError naming T, N and the option.
- Stale pointers: a stub pointer is valid until its registration is released or its connection closes; afterwards
  it may alias a newer registration (FIFO delays this). `Server::onDisconnect` receives the connection id and the
  list of released stub pointers so servers can purge stored pointers; also `onCallbackReleased`.
- Invocation: route by section 4. Arguments are written through the same traits as function calls (D13: no
  implicit copies). Copy-back records registered while writing callback arguments are applied on reply. Handler
  exceptions on the client travel back as Failure; the stub then sets the last error with a code and returns the
  policy value: `CallbackPolicy<T>::onFailure(LastErrorCode, const char*)`.
- `CallbackCall` helpers: `copyBuffer/copyCString` (attached copy required), `resolve(p, heap)` (address inside a
  given heap), `raw(p)` (explicitly unchecked). No silent raw fallback. Opt-in C-string copy for a callback
  parameter: `CallbackStubSet<T, N>{"name", CopyCString<I>{}}` bounded by stack space (error code Exhausted).

## 7. Client and server API (namespace `mpcabi::rpc`)

- `Client` (was Remote) = `rpc::connect(endpoint, ConnectOptions{})` -> movable handle; all members thread-safe;
  `close()`, `isOpen()`, `releaseCurrentThread()`, `stats()`.
  `get<T>(name)`: per-signature pool of MPCABI_MAX_FUNCTION_COUNT thin thunks; same (connection, name) -> same
  pointer; FIFO reuse only after the connection closed; noexcept T supported (D11). `getManual<T>(name, encoder)`.
  `ManualCall<R>(Client&, name)` replaces `ManualCall(remote.runtime())`; helpers `push`, `pushArray`,
  `pushCString`, `pushOutput(ptr, count)` (copy-back), `invoke`.
- Per-call signature fingerprint: structural (arity; per parameter and return: TransferKind, sizeof, alignof,
  is_pointer, is_function_pointer); compiler-independent; mismatch -> RpcError naming the function.
- `Server{endpoint, functions, ServerOptions{stackBytes, callbackStubs, threadOptions, livenessPeriod,
  maxLinksPerConnection, maxResponderThreads, objectNamespace, permissions}}`; copies the FunctionCollection and
  stub registry; `run()`, `requestStop()`, `onConnect/onDisconnect`, `stats()`; inside a server function
  `rpc::currentConnection()` returns the connection id.
- `FunctionCollection::bind(name, fn)`; UseTypes optional.
- Version: `mpcabi::version()` (C++) and `mpcabi_version()` / `mpcabi_protocol_version()` (C).
- Hidden internals: wire, link, listener, control block, runtime types live under `mpcabi::rpc::detail` in headers
  under `include/mpcabi/rpc/detail/` not included by `<mpcabi/rpc.hpp>` except where templates need them.
- Removed: `Rpc` facade class (thin alias `mpcabi::Rpc = mpcabi::rpc` namespace alias is not possible for a class;
  drop it), `get<T, TSlot>` (static_assert with a migration message), QueueCapacity, Server::runtime(),
  Runtime, SharedChannel, WireMessage, conversation/thread ids, createOrOpenAt, DefaultOperationTimeoutMs,
  completeAccept, compiler-spelled callback names, compatibility wrappers, SharedConditionVariable, SharedEvent.

## 8. Error contract

| Case | C++ throwing entry | noexcept trampoline / stub | last error code | C status |
|---|---|---|---|---|
| peer dead or closed, local close | TransportError | policy value | Closed | mpcabi_status_closed |
| protocol violation / mismatch | TransportError | policy value | ProtocolMismatch | protocol_mismatch |
| handshake / link setup timeout | TransportError | policy value | Timeout | timeout |
| limit exhausted | RpcError | policy value | Exhausted | exhausted |
| remote function threw | RemoteError (derives RpcError) | policy value | Remote | remote_error |
| client callback handler threw | n/a (server stub) | policy value | Remote | remote_error |
| abandoned shared state | TransportError / heap nullptr | policy value | Abandoned | abandoned |
| invalid argument / name | RpcError | policy value | InvalidArgument / InvalidName | invalid_argument / invalid_name |
| OS failure | RpcError (os errors translated at the rpc boundary) | policy value | OsError | os_error |

Rules: every exception from an rpc entry point derives from RpcError; os/thread exceptions are translated at the
boundary; the last error is set on failure only and never cleared implicitly; stubs set the last error before the
policy runs.

## 9. Synchronization primitives (mpcabi::thread)

- `SharedWaitWord` {atomic<uint32_t>}: `wait(word, seen, deadline)`, `wakeOne`, `wakeAll`. Linux futex (shared),
  Windows named auto-reset event derived from the owner's object name + role (opened once, cached by the owner).
- `SharedMutex` (heap only): `lock()` is noexcept [[nodiscard]] and returns {Acquired, OwnerDied, Poisoned}; guard
  exposes the result. POSIX robust process-shared mutex, no PI unless MPCABI_POSIX_PRIORITY_INHERITANCE=1 (falls back
  on ENOTSUP; refuses cross-namespace peers). Windows named kernel mutex opened once. Owner death in the heap:
  run the allocator invariant check over the bounded segment set; if it passes, pthread_mutex_consistent (or keep
  the WAIT_ABANDONED ownership) and continue; otherwise poison (POSIX: unlock without consistent; Windows: poisoned
  flag) -> malloc returns nullptr and free is a no-op, both with last error Abandoned. Never throw from free or any
  noexcept path. Minimum glibc 2.26 documented. Never re-initialize a published mutex.
- Removed: SharedConditionVariable, SharedEvent, SharedPriority* names.
- LocalMutex: PI optional with fallback.

## 10. Limits and configuration

- CMake cache variables are the only way to set limits. configure_file generates
  `<mpcabi/config_values.hpp>` (installed) with MPCABI_CONFIGURED_X. `config.hpp` includes it; for each X, if the
  user defined MPCABI_X differently -> `#error "MPCABI_X differs from the value mpcabi was built with"`.
- All mpcabi C++ declarations live in `inline namespace cfg_<fingerprint>` (token-pasted from the layout-relevant
  values) so mismatched modules fail to link; MSVC also gets `#pragma detect_mismatch("mpcabi_config", "<fp>")`.
- Table (class: W = wire, checked at connect by name; C = compiled/ABI; L = local):

| Option | Default | Old | Class | Range |
|---|---|---|---|---|
| MPCABI_MAX_FUNCTION_COUNT | 256 | 32 | C | 1..65535 |
| MPCABI_MAX_CALLBACK_TYPE_COUNT | 64 | 16 | C | 1..4096 |
| MPCABI_MAX_CALLBACK_SLOT_COUNT | 64 | 16 | C | 1..4096 |
| MPCABI_MAX_CALLBACK_OBJECT_COUNT | 256 | 64 | C | 1..65535 |
| MPCABI_MAX_FRAME_DEPTH | 64 | 32 | C | 2..1024 |
| MPCABI_MAX_FUNCTION_NAME_BYTES | 128 | 64 | W | 32..1024 |
| MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES | 512 | 512 | W | 32..4096 |
| MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT | 8 | 8 | W | 0..64 |
| MPCABI_MAX_OBJECT_NAME_BYTES | 128 | 96 | W | 32..200 |
| MPCABI_MAX_HEAP_SEGMENT_COUNT | 256 | 32 | W (heap header) | 1..65535 |
| MPCABI_MAX_FAULT_MAPPED_HEAPS | 64 | 16 | C | 1..1024 |
| MPCABI_MAX_STACK_BYTES | 16 MiB | 64 KiB | bound only | 4 KiB..1 GiB |
| MPCABI_POSIX_PRIORITY_INHERITANCE | 0 | always | C | 0/1 |

Runtime options instead of macros: liveness period, max links per connection (default 256), max responder
threads, handshake timeout, stack bytes (default 64 KiB, rounded up to 64, <= MPCABI_MAX_STACK_BYTES).
No buffer is ever sized by MPCABI_MAX_STACK_BYTES.

## 11. Memory and hot path

- SharedStack storage is sized to the negotiated stackBytes, allocated without value-initialization, and cached
  per (thread, link, nesting level) so a steady-state call allocates nothing.
- Function lookup: plain scan (<= 256 entries).
- Windows: handles opened once per object; no per-message CreateMutex/CreateSemaphore.

## 12. Exit and unload

Process-wide tables are immortal (constant-initialized, trivially destructible, static_asserted) or allocated once
and never freed. Documented: stop the Server and close every Client before unloading the module or returning from
main; never from DllMain or static destructors of a DLL.

## 13. Migration and behaviour changes (copied into CHANGELOG and docs/migration.md)

Source breaks: namespace `mpcabi::rpc`; `Remote` -> `rpc::Client`, `Rpc::connect` -> `rpc::connect`, `Rpc::Server`
-> `rpc::Server` with ServerOptions; `get<T, TSlot>` removed; QueueCapacity removed; Server::runtime()/
runtimeHandle(), Remote::runtime(), Runtime, RuntimeContextGuard, SharedChannel, Listener, WireMessage,
ConversationId, LogicalThreadId removed; ManualCall(Runtime&) -> ManualCall(Client&); CallWriter/CallReader take an
opaque context; SharedPriorityMutex* -> SharedMutex*, lock() returns a result; SharedConditionVariable and
SharedEvent removed; CallbackCall resolve helpers renamed; C API renamed with one status enum; heap malloc/calloc no
longer throw; protocol 4 -> 5; MaxStackBytes 64 KiB -> 16 MiB bound; default StackBytes 8 KiB -> 64 KiB.

Behaviour changes: one client's calls from different threads now run concurrently on different server threads;
server thread_local state is per client thread; callbacks run on the calling thread (sync) or on dedicated mpcabi
threads (async); registering the same handler twice gives two registrations; no implicit char* copies; callback
copy-back applied; links close when their thread exits; first call on a thread performs a handshake; POSIX
priority inheritance off by default; heap owner death recovers or poisons the heap.

## 14. Tests (each proves a decision or a fixed defect)

Owner's rule: no stress testing. Every suite runs once; tests use small counts (a handful of threads or
processes, at most a few dozen iterations) and no long sleeps. Where the list below says "N times" or "10,000",
use the smallest count that still exercises the path (typically 3-20).

D4: 2000 noop() calls far under 2 s; a call blocked 1 s in the server costs the client < 20 ms CPU; an idle
connected pair uses < 50 ms CPU over 2 s. D2: noop() with StackBytes at the max bound costs < 1.5x the 64 KiB
time. D1: wire mismatch fails and names the option; local-only mismatch connects; conflicting -D hits #error
(compile-fail test); separately configured small-limit consumer build. D3: add/sub same signature; pool size.
D5: 8 threads x 1000 calls, each client thread sees one stable distinct server thread id; server thread_local per
client thread; thread exit closes the link and the server thread exits (Server::stats()). D6: async callback from a
server std::thread; two clients get only their own events; firing after close -> fallback + last error Closed;
N+1 registrations -> CallbackError; onDisconnect lists released pointers. D7: (WP shared libs) handler in a shared
library calls a trampoline inside a sync callback and runs on the same server thread; last error visible through
mpcabi_last_error_code(). D8: heap lock owner killed -> recovery or Abandoned; listener survives a killed client.
D9: one test per field class + a header-flipping race under ASan (Linux). D16 and teardown: client shutdown() then
server requestStop() 200 times returns normally; requestStop() inside a server function; close() from inside a
sync and an async handler; Remote destroyed while another thread is in a call; unregister racing a firing loop;
4 server threads firing while the client closes; client killed mid-call (server reaps); server killed and not
reaped by its parent client (call fails within 2 liveness periods); 10,000 short-lived client threads keep the
server's thread count bounded; 257th link -> error naming the option; fork child cannot use the parent's links.
