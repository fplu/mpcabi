# Work package WP-B1: the 0.18 transport

Branch `wpb1-transport` in the worktree named in your prompt, created from the merged result of WP-A
(foundations: config system, SharedWaitWord, robust SharedMutex, liveness tokens, non-truncating names, OS shared
memory options). Read `../rpc-redesign.md` (spec v3) completely: sections 1-5, 8, 10-12 are your scope. Read
`../findings-wpb.md` for the 0.17.2 defects this replaces (do not re-implement the old mechanisms), and
`../style-guide.md` for comments.

## Scope

Build the transport and its runtime core; WP-B2 builds the public client/server API, callbacks and trampolines
on top of it. To keep the tree compiling and tested at every commit, you may keep the old `Remote`/`Server`
classes working on top of the new transport during this package (adapting them), or keep them on the old
transport until WP-B2; choose whichever keeps the existing test suites passing with the least throwaway code, and
say which in your report.

1. **Compiled rpc library.** `mpcabi_rpc` becomes a compiled library (STATIC by default, ready for
   BUILD_SHARED_LIBS later; mark exported symbols with an `MPCABI_RPC_API` macro that expands to nothing for now).
   Per-process and per-thread state lives there, reached through out-of-line accessors: dispatch stack, link
   registry, last error (move `detail::lastErrorState` out of the header), connection serial counter, process
   identity. Templates that serialize user types stay in headers.
2. **Listener** (spec 2.2): lock-free CAS slots, per-slot result words, accept doorbell, reclamation of slots whose
   claimant is dead or stale, immediate failure when full, takeover of a stale listener whose owner is dead,
   "endpoint in use" when alive. Connect waits for the listener to appear up to the handshake deadline (backoff
   bounded by the deadline; the only place without a word to wait on).
3. **Connection control block** (2.3) with individually stored wire values compared at connect (named
   ProtocolMismatch errors), request arrays in both directions (slot i == link index i), release queue, doorbells
   with close bits (3.3), liveness tokens (5.3).
4. **Watchers** N (server, one per connection) and M (client, one per connection, started at connect): serve link
   requests (start responder threads; thread-creation failure -> Rejected), process the release queue (hook for
   WP-B2), watch peer liveness and peer close, publish CLOSED on every mailbox of the connection on death/close,
   reap finished responder threads (5.6). Windows: WaitForMultipleObjects on {doorbell event, peer liveness mutex}
   with no period; Linux: futex wait with the liveness period then OFD probe (+ pidfd when same pid namespace).
5. **Links and mailboxes** (2.4, 2.5, 3.1, 3.2): FULL/CLOSED/STOPPING word, snapshot-then-validate receive,
   drain FULL before honouring CLOSED, Pending/Attached/Abandoned link state, link pinning by shared_ptr,
   mappings released on last reference only, names from nonce + connection id + serial, Linux unlink after
   attach, posix_fallocate, 64-byte alignment, stackBytes rounded to 64, per-link cost formula documented.
6. **Routing and dispatch core** (section 4): dispatch stack scanned innermost to outermost per connection;
   per-thread link registry keyed by process-unique connection serial; thread-exit handling via a trivially
   destructible thread_local pointer whose destructor only publishes CLOSED and wakes; responder loop order
   (push entry, run handler, release invocation, serialize, pop entry, send reply last); request/reply with depth
   checks; nested dispatch while waiting; library threads with signals blocked, names, ThreadOptions hooks.
7. **Lifecycle** (5.4 close, 5.5 stop with STOPPING drain, 5.6 reaping, 5.7 fork handler): no self-joins, no
   joins in destructors, idempotent close, requestStop non-blocking and callable from a server function, run()
   joins and throws RpcError when called on a library thread.
8. **Error types** (section 8): RpcError base; TransportError, RemoteError, ProtocolMismatch info; LastErrorCode
   additions (Closed, Abandoned, Remote, Exhausted...); os/thread exceptions translated at rpc boundaries.
9. **SharedStack** sized by negotiated stackBytes, no value-initialization, buffers cached per
   (thread, link, depth) so steady-state calls allocate nothing (section 11).
10. Remove the old transport pieces once nothing uses them: SharedChannel, WireQueue/WireMessage, the old Listener,
    the pending buffer, conversation/thread routing, legacy SharedConditionVariable/SharedEvent.

## Tests (new `tests/test_transport.cpp` + multiprocess cases; keep every existing suite passing)

From spec section 14, the transport-level ones: D4 CPU/latency guards; D2 stack-size invariance; D5 1:1 thread
pairing (8 threads, stable distinct server thread ids, thread exit closes the link and the server thread exits —
observe via a stats hook); wire-value mismatch names the option; listener survives a killed client and a full
listener fails fast; client killed mid-call -> server reaps; server killed and not reaped by its parent ->
blocked call fails within 2 liveness periods (use a short runtime liveness period in tests); stop drain (client
shutdown() then requestStop(), a few iterations); requestStop() from inside a server function; close() from another
thread while a call is blocked; a few dozen short-lived client threads leave the server's thread count bounded; link
limit error names the option; malformed internal fields (one test per field class) break the link cleanly; a
header-flipping race under ASan on Linux (add an ASan run to your Linux gate for this suite); fork child cannot use
the parent's connection (Linux).

No stress testing (owner's rule): every suite runs once, small iteration counts, no repeated gate passes.

## Gates

Windows gate (Debug + Release + Linux cross-compile) and Linux gate (GCC + Clang, both backends; plus a root run
for userfaultfd and an ASan run of the transport suite), exactly as in WP-A's brief. Then run the benchmark
(benchmarks/rpc_benchmark.cpp, adapted to the API you leave in place) in Release on Windows and in WSL, and include
the tables in your report next to the baselines in `../bench-baseline-0.17.2.txt` and
`../bench-baseline-0.17.2-linux.txt`.
