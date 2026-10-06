
# critic:concurrency

OVERALL: The core design is sound: one link per thread pair, single-slot mailboxes with strict alternation, and nested dispatch on the link the thread is waiting on. It removes 0.17.2's polling, message parking and single-session-thread deadlocks. The failures are at the edges.

1. **Liveness (blocker).** A POSIX liveness check based on kill(pid, 0) cannot see a zombie. When the client is the server's parent and the server crashes, every client wait hangs forever, so the stated 'server killed' guarantee fails. Use pidfd or an OFD lock acquired during the handshake.
2. **Close and shutdown.** Several problems combine:
   - close() and requestStop() have no safe order;
   - the closed state is not in the word the waiter sleeps on;
   - links are not pinned while in use;
   - joins can run on the thread being joined or inside destructors.
   As a result close() can hang or call std::terminate, and server shutdown can drop the final reply, which undoes the drain guarantee added in 0.17.2.
3. **Routing.** §2 must search the whole dispatch stack for the connection, not just the innermost entry. That state must exist once per process, which matters for D7 with a header-only rpc layer.
4. **Handshakes.** Attach and abandon need CAS-resolved state words, and the listener, now used on every thread start, must not keep a poisonable shared mutex or leak slots.
5. **D9.** Validation must snapshot the header first and validate only the snapshot.
6. **Lifetime rules.** The spec needs explicit reapers for exited responders and for connections that have no links, rules for thread_local destructors, and a policy for the ABA reuse of stub and trampoline slots.

Most fixes are local: reorder steps, use one state word with FULL, CLOSED and STOPPING bits, or add a CAS-based state machine. Running a per-connection service thread on each side (M always, N on the server) removes several special cases at once: the 'no M' branch, per-thread liveness polling, listener contention for OpenLink, and the lack of a reaper.

## [blocker] The POSIX liveness check counts a dead but unreaped peer (zombie), a reused PID or a PID from another namespace as alive, so waits never end (§4 Closing links and liveness (peer check))
SCENARIO: An application launches its own mpcabi server as a child process (an out-of-process plugin or host), which makes the client the server's parent. The server crashes and stays a zombie until the client calls waitpid. kill(pid, 0) returns 0 for a zombie. On every liveness tick, every client waiter (T in a call, D_E, M, a listener-slot wait) therefore sees the server as alive. Because of D4 none of these waits has a deadline, so they block forever, and the application never finds out it should reap or restart the server. The guarantee 'server killed while a client waits: client gets TransportError' fails every time in this topology. The tests pass only because tests/support/process_posix.cpp terminate() reaps the killed child at once. The same thing happens after PID reuse (with pid_max 32768 PIDs wrap quickly on busy hosts) and across PID namespaces (for example a container that shares /dev/shm). Across namespaces the PID is meaningless: you get a false 'alive' (hang) or a false ESRCH that breaks healthy links. On Windows, 'OpenProcess(SYNCHRONIZE) once' is safe only if it runs while the peer is known to be alive. If it runs lazily at the first timeout, the PID may already belong to another process. The spec also does not say what happens when OpenProcess fails (different user or integrity level).
AMENDMENT: §4: get the peer-death handle during the handshake, while the peer has just proven it is alive, and never test a bare PID after that. Linux: call pidfd_open(peerPid, 0) at connect/accept. The peer counts as dead when poll({pidfd, POLLIN}, 0) reports it readable; POLLIN is raised at exit, whether or not the process has been reaped. For cross-namespace or pre-5.3 kernels, fall back to an OFD lock: each process holds F_OFD_SETLK on its own byte of the connection control block fd (opened O_CLOEXEC) for the life of the connection, and the peer probes it with F_OFD_GETLK. The kernel drops the lock when the holder exits. (A forked child that does not exec keeps the lock, so prefer pidfd where it is available.) Windows: call OpenProcess(SYNCHRONIZE) inside the handshake. If it fails, fail connect/accept with an explicit error rather than running without death detection. Add a §10 test: the client spawns the server as its own child, SIGKILLs it and does not reap it; the blocked call must throw TransportError within 2 periods.

## [major] The close order lets the server and M create links after 'close every link'; D threads on those links are never stopped, and close() can block forever (§4 Remote::close() ordering)
SCENARIO: A server thread pool fires async callbacks continuously while client thread X calls Remote::close(). Step 2 closes the links that exist at that moment. The control block is marked closed only in the last step, so until then the server still sees the connection as open. Any E whose link was just closed, or that had no link yet, therefore creates a new callback link and posts a request. M keeps running until step 3 and starts D_new, which attaches to a link whose closed flags were never set. The §4 liveness tick checks only link closed flags and the server PID (alive). D_new therefore waits for requests indefinitely, and may even run user handlers after close() has begun; step 3 ('stop ... every D_E') joins it forever. Variants: (a) a thread T that is inside OpenLink when close() runs attaches after close() has returned, and its call executes on the server, which breaks 'calls in flight fail'. (b) After M is stopped but before the control block is marked closed, every E that fires waits the full handshake timeout (10 s default) for an attach that cannot happen. (c) The server has no way to tell 'no M' from 'slow M', so 'the stub fails with the fallback when the client has no M' really means 'fails after the handshake timeout'.
AMENDMENT: §4 close(): (1) Under the core mutex, set closing. From then on, calls, registrations and link creations fail with RpcError. Link creations already in progress are registered in the core table in state Creating; cancel them here by bumping and waking their wait words. (2) Publish clientClosed in the control block (release store) and wake it. The server stops issuing callback-link requests, and every E waiting for attach sees the flag and fails at once. (3) Stop and join M. Before exiting, M rejects every unclaimed request (Requested->Rejected, then wake the requester). (4) fetch_or CLOSED on both mailboxes of every link in the core table. A link enters the table under the mutex before it attaches, and only while closing is false, so no link can appear after this step. (5) Join the D threads, except the calling thread (see the self-join issue). (6) Release the trampolines. Add a control-block flag callbacksReady, set before the first materialize request, so E fails at once when there is no M. Apply the mirror rule on the server: a link is added to a ServerConnection only under its mutex and only while the connection is open. Test: 4 server threads fire callbacks in a loop while the client closes; close() must return within one liveness period and no handler may start after close() has returned.

## [major] close() and teardown can join the calling thread, or run destructors that join on a participant thread: std::terminate or deadlock (§4/§8 joins and teardown destructors)
SCENARIO: (a) An async callback handler running on D_E calls remote.close() or destroys the Remote, for example to unsubscribe on a 'disconnected' event, or an app calling edge_shutdown() (which resets the static EdgeState in docs/remote-c-abi.md) from its display callback. close() 'stops every D_E', which includes the calling thread. std::thread::join on the current thread throws resource_deadlock_would_occur inside a noexcept function, which calls std::terminate. (b) Guards, getManual callables, trampolines, D threads and in-flight calls all promote weak_ptr<RemoteCore>. If another thread destroys the Remote meanwhile, the last shared_ptr is released on one of these participant threads, possibly D_E or M. If ~RemoteCore joins threads, that is a self-join. (c) On the server, every stub call promotes weak_ptr<ServerConnection>. If the connection closes during the call, the last reference drops on the calling thread: either an S_T of that same connection (self-join) or an arbitrary user thread. If ~ServerConnection joins its S_T threads, it deadlocks or terminates. On Windows, if that last release happens inside a thread_local destructor (which runs with the loader lock held), any join deadlocks against threads that need the loader lock to exit.
AMENDMENT: §4/§8: only close() and the Server stop path perform joins, on the thread that calls them, and they never join that thread itself. If close() runs on a D thread, that thread is detached and keeps its own shared_ptr to the core; it finishes its handler, sends its reply (which fails if the link is CLOSED) and then exits. RemoteCore and ServerConnection destructors never join, never block, and never take a mutex that a participant thread can hold; they only release memory, mappings and handles. close() is idempotent: a concurrent second caller waits for the first to finish, except a D thread, which returns at once. Document that close() blocks until handlers running on other D threads return, so it must not be called while holding a lock those handlers take. Tests: close() from inside an async callback; the Remote destroyed on thread A while thread B is inside a call.

## [major] requestStop closes links and joins S_T threads: final replies are dropped, and calling it from a server function joins its own thread (§4 Server side / Server::requestStop())
SCENARIO: (a) The repository's own shutdown pattern breaks. In tests/multiprocess_peer.cpp, runServer binds shutdownServer(), which only sets gStopRequested; the main thread polls that flag every 10 ms and then calls server.requestStop(). runStopClient requires stopRemote() == 0. Under §4, requestStop closes the link of the S_T that is executing shutdownServer. If that happens before S_T stores its reply (S_T descheduled between the function's return and the store), the reply is refused. If the reader checks the closed flag before the Full state, the reply is discarded even after it was stored. Either way the client gets TransportError instead of 0. This makes the test flaky and undoes 0.17.2's 'drain messages queued before close, preserving final RPC returns during teardown' (CHANGELOG). (b) A server function that calls server.requestStop() directly, the natural way to write a 'shutdown' RPC, runs on S_T. Joining that S_T is a self-join (terminate), and waiting for in-flight dispatches to finish means waiting for itself.
AMENDMENT: §4: requestStop() is non-blocking and may be called from any thread, including an S_T. It stops the listener, sets a STOPPING bit in the client-to-server mailbox word of every call link, and wakes it. An idle responder that sees STOPPING without FULL exits. A responder in the middle of a dispatch ignores STOPPING: nested traffic for that call continues, it sends its reply, and then exits. A top-level request that arrives after STOPPING gets a Failure reply 'server stopping'. A responder sets CLOSED on its links only after its last send, and a receiver always consumes a FULL message before reporting CLOSED (see the mailbox issue). Joins happen only in run() or ~Server on the controlling thread, never on an S_T; run() returns once every responder has exited. Document that run() waits for in-flight server functions. Test: run the existing client-stop flow 1000 times with an injected delay before the reply store.

## [major] Closed flags are not in the word the waiter sleeps on: close wake-ups get lost, send versus close has no defined outcome, and spurious wakes read as protocol violations (§1 Mailbox / §4 / §5 wait primitives)
SCENARIO: Linux: waiter T checks the LinkHeader closed flag and sees 0. Closer X then sets the flag and calls FUTEX_WAKE, but nobody is sleeping yet. T then calls FUTEX_WAIT(&state, Empty); the value has not changed, so T sleeps for a full MPCABI_LIVENESS_PERIOD_MS. Any close, stop or thread-exit wake can be lost this way. As a result, Remote::close() (which joins D threads), the server stop path (which joins S_T threads) and S_T exit after a client thread exits can each take up to one period; if waits were untimed, this would be a permanent hang. Send racing close: the sender reads 'not closed', the closer sets closed, then the sender stores Full. The reverse can also happen: the close handling clobbers a Full reply. The spec defines neither the winner nor whether a Full message that is already queued gets delivered. §2 also says 'anything else -> protocol violation'. On Windows, a receiver that finds Full on its fast path consumes the message before the sender's SetEvent, which leaves the auto-reset event signalled; the next wait then returns with an Empty mailbox. Read literally, that breaks a healthy link.
AMENDMENT: §1/§5: use one 32-bit word per mailbox with three bits: FULL (1), CLOSED (2) and STOPPING (4). The closed flags leave LinkHeader. Producer: write the header and payload extents, then CAS the word from a value with neither FULL nor CLOSED set to that value | FULL (acq_rel), then wake. If the CAS fails because FULL is set, that is a protocol violation; if CLOSED is set, throw TransportError. Consumer loop: v = load(acquire). If v & FULL: snapshot, validate and copy out, then fetch_and(~FULL, release), and deliver the message. Else if v & CLOSED: throw TransportError. Otherwise wait(word, v). A wake that finds neither bit set simply waits again and is never an error. Close, from any thread, is fetch_or(CLOSED) on both mailboxes followed by a wake of all waiters. Because close changes the very value being waited on, a futex waiter cannot miss it. A FULL message is delivered even when CLOSED is also set, so queued replies are drained.

## [major] Link lifetime during close is unspecified: close() can unmap a link that a blocked thread is still using (§4/§8 link lifetime)
SCENARIO: Thread T is blocked in a call on link L, or is dispatching a callback from L with L on its dispatch stack. Thread X calls Remote::close(), which §4 explicitly allows. The core holds the only strong references (the thread registry holds weak ones). So if close() removes L from its table, the mapping is unmapped and the cached event handles are closed while T is still inside wait or send. T then reads an unmapped state word (SIGSEGV or access violation), or calls SetEvent on a handle value that Windows has already reused for an unrelated object. The same applies to responder threads, and to the server side when a ServerConnection closes.
AMENDMENT: §4/§8: a call pins its link with a shared_ptr for its whole duration. Every dispatch-stack entry holds a shared_ptr to its link, and D and S threads hold one for as long as they live. close() only sets CLOSED, wakes, and drops the core's own references. The link's destructor, which runs when the last pin is released, unmaps the memory and closes the handles.

## [major] Link selection looks only at the innermost dispatch entry, so a re-entrant call across interleaved connections goes to a new thread (§2 Which link a call uses)
SCENARIO: Client-side example: server A thread E holds mutex mA and fires async callback cb1 (connection C1), which runs on client thread D_E. cb1 calls server B through connection C2, using D_E's own call link. B calls client callback cb2, which runs nested on D_E. cb2 then calls A.h() on C1. The innermost entry belongs to C2, so §2 picks D_E's own call link for C1: an OpenLink, and a new server thread S runs h. h locks mA and deadlocks. Yet E, the thread that fired cb1, is blocked on K_E and could run h, which is what would happen in-process. Server-side mirror (proxy): S_T runs f for client T. f calls server B through S_T's own link; B calls back into A on S_T, and that code invokes T's callback. The innermost entry is the B link, so the callback goes to a new D_{S_T} on the client instead of to T, which is blocked in f. That breaks thread affinity and deadlocks on any lock T holds. §2's 'all of this matches in-process behaviour' does not hold.
AMENDMENT: §2: for a call or a stub invocation on connection C, scan the dispatch stack from innermost to outermost, and send a nested request on the link of the first entry that belongs to C. The peer of every entry on the stack is blocked in its wait loop on that link, so strict alternation still holds. Use the thread's own link for C only when no entry on the stack belongs to C. Add §10 tests for both scenarios, asserting that the inner call runs on the original thread.

## [major] Nothing decides whether a late attach or the creator's timeout removal wins; a late opener hangs or serves a dead link forever (§3 Creating links (both handshakes))
SCENARIO: Call link: T reads the published name and opens the link at t = timeout - epsilon. S_T times out and 'removes the link' (unlink and unmap; no closed flag is defined for this path). T then stores 'attached' and sends its first request into a link that no thread will ever read. The server process is alive and no closed flag is set, so T waits forever. Callback link: E times out and abandons the link, but M starts D_E late. D_E attaches and waits for requests on a link that E will never use, so D_E never exits and the next Remote::close() blocks joining it. Control block: E1 abandons request slot k, then E2 reuses slot k while M is still copying E1's link name. M reads a torn name, and E2's request is lost until its own timeout. Finally, neither handshake wait is required to watch peer liveness or the connection-closed flags, so a dead peer costs the full handshake timeout.
AMENDMENT: §3: give each link a 32-bit state word with transitions Pending -> Attached (by the opener, CAS) or Pending -> Abandoned (by the creator on timeout or cancel, CAS, which also sets CLOSED on both mailboxes). Whoever loses backs off. An opener that finds Abandoned closes its mapping, retries link creation once, then fails. A creator that finds Attached proceeds even if its deadline has passed. The creator never unlinks until its own CAS has won. Control-block request slots follow Free -> Requested(seq) -> Claimed -> Done or Rejected. M claims with a CAS before reading the payload; E abandons with CAS Requested -> Abandoned. M validates the claimed payload (index below the limit, NUL-terminated valid name) and enforces the link limit itself (D9). Wait words use eventcount discipline. Writer: write the payload, release-store the state, fetch_add the word, wake. Waiter: seen = load, scan, wait(word, seen). Handshake waits tick on the liveness period and fail early on peer death, listener stop or connection closed.

## [major] Routing every thread's OpenLink through the shared listener inherits a poisonable process-shared mutex, slot leaks and polling (§3 Call link via listener / §7 SharedMutex)
SCENARIO: With OpenLink on the listener, every new thread of every client takes the listener mutex (allocate, wait for accept, release). (a) A client killed while holding the mutex (kill -9 during a burst of thread starts, or the existing die-holding-a-mutex test aimed at the listener) hands EOWNERDEAD or WAIT_ABANDONED to the next locker. Under §7 the mutex is then poisoned and every later lock throws. The server can never accept another connection or create another call link, even though existing links keep working; 'server keeps serving others' quietly becomes 'no new threads, ever'. (b) A live, misbehaving client can hold the mutex forever. The accept thread and Listener::requestStop then block, so ~Server hangs; this goes beyond D9's 'can break the link'. (c) A client killed after its slot reached Requested or Accepted never releases it, because ClientConnector::releaseSlot runs only on the client. After 64 such deaths the listener is permanently full. (d) Today's allocateSlot and initializeIfNeeded sleep-and-retry loops would remain, which violates D4. Waiting for a free slot also has many waiters, which contradicts §7's 'one waiter by design'.
AMENDMENT: §3/§7: make the listener lock-free. A slot holds {state, claimant pid, seq, request, result}. The client CASes Free -> Claimed, writes the request, release-stores Requested, then bumps and wakes the accept eventcount, whose only waiter is the accept thread. The accept thread CASes Requested -> Creating, writes the result, then CASes Creating -> Accepted or Rejected. That CAS fails if the client has cancelled with a CAS to Cancelled. It then wakes the slot's result word, whose only waiter is the requester. The requester reads the result and stores Free. On each liveness tick, the accept thread reclaims slots whose claimant is dead or older than the handshake timeout. A full listener fails at once with RpcError, or the requester retries on its own liveness tick. The listener then needs no SharedMutex, no condition variable and no manual-reset event, and SharedMutex is left only for the heap. Better still, take OpenLink off the listener entirely (see simplifications).

## [major] 'Validate, copy out' reads header fields the peer can write twice, so a racing peer defeats D9 validation (§1 Mailbox receive / §5 validation (D9))
SCENARIO: The receiver validates the extents (top <= bottom <= stackBytes), the pointer-copy count and string termination in shared memory, then does the copy using the same fields read again from shared memory. A misbehaving peer thread rewrites topBytes, bottomOffset or the count, or the NUL byte, between the check and the use. memcpy then writes past the local SharedStack (heap overflow), or the copy table is read past the end of its array. That is exactly the 'corrupt the local process through mpcabi's own metadata' that D9 forbids. The same pattern applies to LinkHeader fields (stackBytes, stride) read at open and again later, to listener-slot and control-block payloads (link names, indices), and to forcing NUL into errorText or functionName in shared memory and then using the shared copy.
AMENDMENT: §1/§5: after the acquire load that observes FULL, copy MessageHeader into a local object with a single memcpy. Force the NULs and validate only that local copy. Compute the payload copies only from the validated local values, and never read a shared header field again for that message. Likewise, read LinkHeader, control-block and listener-slot fields once into locals at open or claim time, and use only the locals afterwards. User payload bytes may still change during the copy; under D9 that is the user's problem.

## [major] No thread is responsible for joining exited responders or reaping connections that have no links: unbounded growth and stub exhaustion (§4 joins and reaping)
SCENARIO: (a) A client that runs each request on a fresh thread (thread-per-task, std::async) closes a link every time a thread exits. Each S_T exits, but §4 only says it 'is joined by its owner (server connection)', and a ServerConnection has neither a thread nor a trigger, so the joins wait until the connection closes. On Linux each exited, unjoined pthread keeps its stack mapping (8 MiB by default) and its TID. A long-lived connection therefore grows until thread creation or mmap fails, for every client. The same happens to D threads on the client when server threads churn. (b) A client that dies right after connecting (the existing SurvivesUncleanClientExitAndAcceptsNextClient scenario) has no links, so no server thread ever waits on it, and its ServerConnection and control block are never reaped. Now take a client whose only remaining links are callback links because the registering thread has exited: when it dies, no S_T notices. Its stub entries stay allocated and count against MPCABI_MAX_CALLBACK_SLOT_COUNT for live clients until the server restarts.
AMENDMENT: §4: name the reapers. Server: the accept thread (or the per-connection thread N, see simplifications) wakes on its liveness tick and whenever a responder exits; an exiting responder sets finished and bumps the reaper's word. The reaper moves finished threads out under the bookkeeping mutex and joins them after releasing it. It also checks every connection's client liveness and tears down dead connections (release stub entries, close links). Client: M does the same for D threads and for the server's liveness. Test: 10,000 short-lived client threads, each making one call on a single connection, must leave the server's thread count bounded.

## [major] §2 needs a single per-process instance of the dispatch stack and link registry, but mpcabi::rpc is header-only and mpcabi::thread is a static library (§2 dispatch stack / D7)
SCENARIO: mpcabi_rpc is an INTERFACE target and mpcabi_thread is a STATIC library (CMakeLists.txt). Today's per-thread state is either inline header thread_locals (Runtime::threadStates_, currentRuntime_) or has internal linkage (gCurrentThreadContext). If §2's state is placed the same way, each module gets its own copy: always on Windows, and on Linux with hidden visibility or internal linkage. Example: plugin A receives a synchronous callback on T, and the dispatch entry is pushed onto A's copy of the stack. The handler, compiled into plugin B, calls the server through B's trampoline. B's stack is empty and B's registry has no link, so OpenLink creates a second server thread for T and the call runs there. Meanwhile S_T, holding its locks, is waiting for the callback, so the call deadlocks and the 1:1 identity guarantee breaks. Likewise, a stub compiled into module A and invoked from module B's code during an active B dispatch is sent async instead of nested.
AMENDMENT: §2/§8: make the dispatch stack, the per-thread link registry and the RemoteCore registry reachable only through non-inline functions defined in one compiled translation unit of the rpc library, never as inline or header thread_locals. The D7 work package can then export them from a single shared module. Until it does, document that mpcabi must be linked into exactly one module per process.

## [major] Freed stub entries and trampoline slots are reused immediately, so stale pointers silently reach another client or another function (§6 stub table / §8 trampolines)
SCENARIO: Stub pointers and trampolines are plain function addresses, so a caller that holds only the pointer has no way to check the entry's 'generation'. Suppose the server keeps a subscriber list (D6). Client A subscribes, gets stub #0, then crashes, and the server is not told. Client B subscribes and also gets #0. Every event sent to A's stale entry now goes to B: B receives duplicates and other clients' data. Trampolines: after r1.close() releases r1's 'add' slot k, r2.get<int(*)(int,int)>('sub') reuses slot k. A caller still holding r1's pointer now calls r2's sub instead of getting the RpcError that §8 promises. In addition, the {weak_ptr, object id} pair cannot be read atomically: a stub call that races a release and a reallocation can pair connection A's weak_ptr with B's object id.
AMENDMENT: §6/§8: protect each stub table and the trampoline pool with a mutex. A stub copies (shared_ptr<ServerConnection>, object id) once under that mutex and never touches the entry again. This also makes self-unregistration from inside the callback safe: E dispatches that release nested while it is still inside the stub. Allocate from a FIFO free list (oldest freed first) so that reuse is as far away as possible. Add an optional release hook to CallbackStubSet: it is called outside any lock, with the stub pointer, whenever an entry is freed for any reason (unregister, client close, client death), so servers can purge pointers they have stored. Reuse a trampoline slot only after its core is closed or expired, again FIFO. Document that after a release, a stale pointer may reach a newer registration.

## [major] Thread-exit cleanup through thread_local destructors has no rules for ordering, locking or later use (§4 thread-exit cleanup)
SCENARIO: (a) Windows runs thread_local destructors from the loader's thread-detach notification, with the loader lock held. A registry destructor that takes the core mutex or blocks, or that ends up holding the last shared_ptr<RemoteCore> (because the Remote was destroyed concurrently) and runs close() or joins, deadlocks against threads that need the loader lock to start or exit. The same applies to server user threads whose destructors close their callback links. (b) Destruction order: the main thread's thread_locals are destroyed before static objects. A static RemoteCallbackGuard destroyed at exit, or a user thread_local that unsubscribes in its destructor, calls unregisterCallback and then __mpcabi_release_callback on a thread whose registry is already gone. That either uses a destroyed thread_local (undefined behaviour) or re-creates it with no destructor. (c) A thread that never called the server, such as a GUI thread disposing of a subscription, has to run a full OpenLink and get a new S_T just to send one release request.
AMENDMENT: §4: make the registry a trivially destructible thread_local pointer to a heap object, plus a 'destroyed' flag. Its destructor does only lock-free work: promote each weak link reference, fetch_or CLOSED, wake, drop the references. It never joins and never takes a library mutex, and it sets destroyed when done. After that, calls from that thread fail with RpcError; guards swallow the error, and the server frees the entries when the connection closes anyway. A release request that would need a new link is posted through the connection control block, or deferred to the next call on any existing link, instead of creating a link. Closing the same link from close() and from thread exit is idempotent (CAS).

## [minor] Any exit from a link endpoint other than a protocol violation or peer death leaves the peer waiting forever (§2/§4 endpoint exit paths)
SCENARIO: S_T or D_E leaves its loop because of std::bad_alloc while allocating a local stack, a SharedSyncError, or a bug. The allocation risk is real: SharedStack allocates MaxStackBytes, which becomes 16 MiB per stack under the new bound, and each dispatch and each nesting level needs three stacks. The link is not marked CLOSED and the peer process is not dead, so T waits forever. The same happens when an initiator's wait throws for a local reason after its request has already been sent.
AMENDMENT: §4: every link endpoint holds an RAII guard. On any exit from a responder loop, or from a wait that throws, the guard sets CLOSED on both mailboxes and wakes. Any exception inside transport code means 'link broken'. SharedStack allocates the negotiated stackBytes, not MPCABI_MAX_STACK_BYTES.

## [minor] The dispatch entry must be popped before the reply is sent, and no user code may run after the reply (§2 nested dispatch)
SCENARIO: A one-shot callback whose lambda captures a RemoteCallbackGuard unregisters itself during its own invocation. As CallbackStore does today (releasePending), the handler is then destroyed when the invocation ends. Suppose that destruction runs after the reply was sent but before the dispatch entry is popped. The captured guard's release RPC is then sent 'nested' on a link whose peer is no longer waiting and may be sending its next request. The two requests cross, and a later nested reply arrives while the other side is waiting for a different frame, which the spec treats as 'protocol violation, link broken'.
AMENDMENT: §2: in each dispatch, run the handler, finish the invocation release (destroy the handler and its captures), serialise the result, pop the entry, and send the reply as the very last action. Anything that runs after the send runs as a top-level call.

## [minor] Link object names are unspecified, and a reused name collides with an object that is still open (§3/§5 link naming)
SCENARIO: Windows keeps a section or event alive while any handle to it is open, and SharedMemory::createNew rejects ERROR_ALREADY_EXISTS. If link names reuse a per-connection index, or connection ids restart at 1 after a server restart (POSIX leaves stale /dev/shm objects behind, and createNew uses O_EXCL), link creation fails spuriously, or a new link's events are shared with handles still held for a stale link.
AMENDMENT: §3/§5: build the link name from the endpoint, a server-instance nonce (pid plus start time), the connection id, and a link serial that is never reused within the server instance. Event names derive from it.

## [minor] The per-thread link registry must not be keyed by core address or connection id (§2 thread link registry)
SCENARIO: A new RemoteCore can be allocated at a freed core's address while a pinned link of the old core is still alive, and two servers can hand out the same 64-bit connection id. A thread looking up 'its link for C' would then send calls to the wrong server.
AMENDMENT: §2: key the registry by a process-unique core serial that is never reused, and store the weak_ptr<RemoteCore> in the entry so identity can be verified.

## [minor] Because a link lives as long as its initiator thread, MPCABI_MAX_LINKS_PER_CONNECTION failures are permanent for the affected threads (§3 link limit)
SCENARIO: A server pool of 100 long-lived threads fires events to one client. Threads 65 to 100 fail every callback (fallback value plus last error) for as long as the first 64 threads live. In the same way, client thread 65 of a 128-thread pool fails every call. A stub cannot throw RpcError, so §3's wording does not apply to callbacks.
AMENDMENT: §3: state that the failure persists until a linked thread exits or the connection closes. Have stubs report a distinct last-error code (Exhausted). Either size the default from expected pool sizes, or allow idle callback links (initiator not in a call) to be closed, accepting that a re-created link gets a new D thread.

## [minor] Re-entrancy is per connection, so 'matches in-process behaviour' is false across connections (§2 claim of in-process equivalence)
SCENARIO: Take two Remotes in one client connected to the same server, or two processes that are each other's server. Client T calls f through C1, f calls back into T, and the handler calls the same server through C2. The server runs that call on S_T(C2), not on S_T(C1), which is blocked in f. A server lock that f holds across the callback deadlocks, and the server's thread-local state differs between the two threads.
AMENDMENT: §2: document that nesting works per connection, describe this cross-connection deadlock, and recommend one Remote per server per process.

## [minor] Poisoning the heap mutex turns a single client death into a permanent heap outage for every process (§7 SharedMutex (heap))
SCENARIO: A client killed inside ClientHeap::malloc or free leaves EOWNERDEAD or WAIT_ABANDONED behind. Under §7, every later heap operation, in the server and in all other clients, then throws for the rest of the heap's life. For copy-free applications that contradicts 'server keeps serving others'.
AMENDMENT: §7: either document heap failure as fail-stop for the whole endpoint, or, on owner death, run the existing allocator invariant check over the bounded segment set. If the check passes, call pthread_mutex_consistent (or accept the WAIT_ABANDONED ownership on Windows) and continue; poison the mutex only if the check fails.

## [simplify] §7 SharedConditionVariable
CURRENT: A process-shared condition variable built from a sequence word plus futex on Linux and a generation-counted semaphore on Windows, promising that a waiter that dies leaves no state behind and that a broadcast wakes exactly the waiters registered before it.
SIMPLER: Delete it. Once the listener uses wait words, no transport or heap site waits on a condition; every wait site is a single-waiter SharedWaitWord with eventcount discipline. This also removes a Windows primitive whose two promises cannot both hold with one counting semaphore: a token released for a waiter registered before the broadcast can be taken by a later waiter, and a registered waiter that dies leaves a token behind that later causes a spurious wake.

## [simplify] §3/§7 listener
CURRENT: The listener keeps a robust, poisoning SharedMutex, condition variables, a manual-reset request event and the sleep-retry loops in allocateSlot and initializeIfNeeded.
SIMPLER: Use lock-free slots: CAS state transitions that carry the claimant pid and a sequence number, one eventcount word for the accept thread, and one result word per slot. No mutex, no condition variable, no event, no polling. SharedMutex is then used only by the heap.

## [simplify] §3 call-link creation
CURRENT: OpenLink requests go through the public listener, are handled by the single accept thread, and share the 64 slots with connect requests from every client.
SIMPLER: Mirror the callback path. The connection control block gets a client-to-server request array (slot i = link index i), served by a per-connection server thread N that creates S_T; the listener handles only Connect. One mechanism covers both directions, per-connection limits are checked locally, clients no longer contend with each other, and N also serves as the server-side watcher and reaper for its connection.

## [simplify] §3/§4 liveness and M
CURRENT: Every wait is timed by MPCABI_LIVENESS_PERIOD_MS and checks the closed flags and the peer PID itself; M exists only after the first callback registration.
SIMPLER: Start M at connect and N at accept, and make them the only liveness watchers. On Windows a watcher can block in WaitForMultipleObjects on the control-block event and the peer process handle, with no period at all; on Linux each connection needs one timed futex wait. On peer death or close, the watcher sets CLOSED (fetch_or) on every mailbox of the connection and wakes them. All other waits become untimed, except handshake deadlines. Periodic wakeups drop from O(threads) per second to O(connections), Windows meets D4 strictly, and the 'no M, return the fallback' branch disappears.

## [simplify] §1/§5 frame ids
CURRENT: A per-link frame counter lives in the shared link header and is incremented by both processes.
SIMPLER: A reply always answers the innermost outstanding request on its link (strict LIFO), so each side can number its own requests locally, or simply use the nesting depth, and check replyTo against its local stack. No shared mutable counter is left for a peer to corrupt.

## [simplify] §1/§4/§5 mailbox and link state
CURRENT: An Empty/Full state word per mailbox, plus an attach flag and closed flags in LinkHeader.
SIMPLER: One word per mailbox with FULL, CLOSED and STOPPING bits. For call links, the first request doubles as the attach: S_T waits for the first FULL until the handshake deadline and abandons with a CAS from 0 to CLOSED. Only callback links need a separate attach word. Fewer words, a single place where races are resolved (a CAS on the word being waited on), and no lost wake-ups.

## [simplify] §3 control-block link requests
CURRENT: A 'fixed array of link requests' with its own slot allocation, separate from the link limit.
SIMPLER: Request slot i belongs to link index i, and the array holds MPCABI_MAX_LINKS_PER_CONNECTION entries per direction. Allocating the link index, which already enforces the limit, also allocates the request slot, so there is no second exhaustion case.

## [simplify] §6/§8 entry and slot allocation
CURRENT: The stub table 'allocates a free entry' and the trampoline pool takes 'otherwise a free slot', with no allocation order specified.
SIMPLER: A FIFO free list (oldest freed first) under the table mutex. It is O(1), deterministic, and puts the most distance between a release and its reuse, which limits stale-pointer ABA.

## [simplify] §4 Remote::close() and callback release
CURRENT: Keeping 0.17.2's unregisterAllCallbacks behaviour means close() sends one __mpcabi_release_callback RPC per registration.
SIMPLER: Send no per-callback RPCs during close. Publishing clientClosed in the control block makes the server free all of the connection's entries in one step, and close() no longer depends on any link or round trip.


# critic:api

OVERALL: Verdict: the redesign fixes real 0.17.2 defects (1 ms polling, silent trampoline overwrite, synchronous-only callbacks, one session thread serializing each client), but two parts would ship hazards as written. First, the '-D or CMake cache variable' configuration path silently corrupts memory whenever a TU or module disagrees with the compiled mpcabi libraries. Second, poisoning the listener lock lets one crashed client permanently stop, or std::terminate, the whole server.

Much of the user-facing contract is left undefined:
- teardown: requestStop drops in-flight replies and can join its own thread; unregister/close have no rule against handlers running concurrently; release paths need a per-thread link and touch destroyed TLS at exit
- capacity: stub tables silently become process-wide; links are capped at 64 per connection with no way to release one
- pointer reuse: kept stub and trampoline pointers can silently reach another client or connection
- the error contract: handler failures, recorded decision 13 missing, exceptions not derived from RpcError, no C codes for abandoned/closed
- where the thread-local state D7 depends on lives
- the C-string rule, which contradicts recorded decision 15
- who owns liveness checks, and pid probes
- a D9 double fetch on receive
- the fingerprint's scope, with the heap layout uncovered
- §10 does not fully prove D1, D2, D4, D7, D8 or D9.

Compile-time breaks vs 0.17.2:
- get<T, TSlot>, QueueCapacity and the queue constants
- Server::runtime()/runtimeHandle(), and implicitly Remote::runtime(), Runtime and RuntimeContextGuard
- ManualCall(Runtime&), used by vector_math and the benchmarks, with no replacement specified
- the Runtime parameters of CallWriter, CallReader and CallbackCall
- SharedChannel, Listener(queueCapacity), WireMessage, ConversationId, LogicalThreadId, ThreadContext
- SharedPriorityMutex* renamed, with lock() now throwing
- MaxStackBytes 64 KiB → 16 MiB, default StackBytes 8 → 64 KiB, protocol 4 → 5.

Silent behaviour changes:
- one client's server functions run concurrently, and server thread_local state is per client thread
- callbacks run on the calling thread or on mpcabi threads, async callbacks exist, and stub capacity is per process
- registering the same lvalue twice no longer shares a pointer; char* is no longer copied; callback copy-back is applied
- links close at thread exit; each thread's first call does a handshake and can fail; at most 64 threads per connection
- POSIX priority inheritance is off by default, and a dead heap-lock owner poisons the heap.

What a C-ABI facade author must now do:
- replace ManualCall(remote.runtime()) and drop TSlot
- register for its whole lifetime any callback the server may keep, using per-call guards only for synchronous callbacks
- make handlers thread-safe and free of thread affinity, and use the proposed thread hooks for COM/JNI/CUDA setup
- never unregister or close while holding locks their handlers take, nor from DllMain or static destructors; call shutdown explicitly
- treat TransportError (outcome unknown) separately from RpcError, and either catch around throwing trampolines or use noexcept signatures once decision 13 is specified
- stop relying on implicit char* copies
- release per-thread links from pool threads
- make server code thread-safe even for a single client.

## [blocker] Overriding limits with -D silently breaks ODR against the compiled libraries, other targets and other modules (§9 (configuration mechanism))
SCENARIO: The compiled libraries (mpcabi_os, mpcabi_thread, mpcabi_heap; static today, shared under D7) and the public headers both bake limits into object layouts. SharedHeap contains std::array<os::SharedMemory, MaxHeapSegmentCount> segments_ (heap/shared_heap.hpp:186). HeapControlBlock::segments and SegmentRecord::name are sized by MaxHeapSegmentCount and MaxHeapNameBytes. os::isValidObjectName is inline. Suppose a consumer does what §9 allows and adds -DMPCABI_MAX_HEAP_SEGMENT_COUNT=512 to its own target, but links an installed or differently configured mpcabi_heap built with 256. Its TU then sees a 512-based sizeof(ClientHeap) while shared_heap.cpp uses the 256-based layout, giving silent heap or stack corruption. The same mismatch reaches: consumers that do not use CMake (they get the #ifndef defaults, not the cache values the libraries were built with); a wrapper that links mpcabi PRIVATE but exposes mpcabi types in its headers; C++20 header units, which ignore the importer's macros; and two shared objects built with different values, where ELF interposition merges same-named inline or template statics (the §8 trampoline pool, the §6 stub table) even though their sizes differ. WP1's PUBLIC compile definitions cover in-tree CMake consumers only. A -D of a limit that only compiled code uses, such as MPCABI_MAX_FAULT_MAPPED_HEAPS (MaxRegisteredFaultHeaps in fault_mapping_registry.cpp), silently does nothing. The attach fingerprint compares processes, never TUs or modules inside one process.
AMENDMENT: Replace 'overridable with -D or CMake cache variables' with three rules. (1) The validated cache variables are the only way to set a limit. configure_file generates an installed <mpcabi/config_values.hpp> holding MPCABI_CONFIGURED_X. config.hpp includes it and, for every X: #if defined(MPCABI_X) && MPCABI_X != MPCABI_CONFIGURED_X then #error 'MPCABI_X differs from the value mpcabi was built with; reconfigure mpcabi'; otherwise it defines MPCABI_X from the configured value. This needs no compile definitions and works with any build system. (2) Put all mpcabi C++ declarations in a generated inline namespace cfg_<fingerprint of all limits>, so any remaining mismatch becomes a link error and differently configured modules never interpose. Add #pragma detect_mismatch('mpcabi_config', '<fingerprint>') for MSVC. (3) The small-MPCABI_MAX_FUNCTION_COUNT test becomes a separately configured consumer build, like the installed-package gate, plus a compile-fail test that hits the #error.

## [blocker] Poisoning the listener lock turns one client crash into a permanent server-wide outage or a std::terminate (§7 SharedMutex + §3 listener)
SCENARIO: Clients take the listener mutex in ClientConnector::allocateSlot, waitUntilAccepted and releaseSlot, and §3 now puts the listener on every new client thread's first call (OpenLink). A client can be killed inside one of those short critical sections: a crash, TerminateProcess or SIGKILL from a supervisor during startup, or connection churn. That produces EOWNERDEAD or WAIT_ABANDONED, and §7 then poisons the lock so that every later lock throws. From then on no client can connect and no new thread of an existing client can open a link. Worse, Listener::accept, tryCompleteAccept and rejectAccept are noexcept, and SharedMutexRef::lock() used to be noexcept, so a throwing lock inside them std::terminate()s the server. 0.17.2 on Windows treats WAIT_ABANDONED as acquired and keeps accepting. ServerKeepsAcceptingWhenOneSessionMutexOwnerDies encodes 'one dead client must not stop the server', and D9 says a misbehaving peer may only break its own link.
AMENDMENT: §7: apply poisoning to the shared heap only. §3: the listener must not depend on a lock that clients can die holding. Preferred design: slot states move by CAS (Free→Claimed→Requested by the client; Requested→Creating→Accepted or Closed by the server; cancellation by CAS). The client waits on a per-slot SharedWaitWord and the accept thread on one listener doorbell word. The server validates slot payloads (D9) and reclaims Claimed slots whose owner is dead. The listener then uses no SharedMutex and no SharedConditionVariable. Fallback design: a recoverable listener lock; on owner death the server revalidates every slot, marks the dead requester's slot Closed, and calls pthread_mutex_consistent or clears the abandoned state. Also move OpenLink off the listener (simplification 3), and keep the dead-owner multiprocess test, retargeted at the listener.

## [major] requestStop() as specified loses in-flight replies, and self-joins when called from a server function (§4 + §8 (Server::requestStop))
SCENARIO: The README, examples/readme/peer.cpp, examples/vector_math/server.cpp and tests/multiprocess_peer.cpp all stop the server the same way. The client calls shutdown(), the server function sets a flag, and main notices the flag and calls server.requestStop(). Under §4, requestStop closes every link and joins every S_T. If main runs between the flag store and S_T publishing the Return, the client's shutdown() throws TransportError. runTrivialClient then exits with failure, and proxy_shutdown() (noexcept) calls gOwnerShutdown(), which throws, so the proxy hits std::terminate. 0.17.2 rules this out: the normative 'Graceful shutdown sequence' drains queued replies after closure. Separately, requestStop() is noexcept and may be called from inside a server function. There it joins its own S_T thread, which raises std::system_error inside a noexcept function and terminates.
AMENDMENT: §4/§8: (1) requestStop() only sets 'stopping', stops accepting and wakes waiters; it never joins. Joins happen in run() or ~Server on the owning thread. If either runs on an S_T, it throws RpcError instead of self-joining. (2) Close links in two phases: an idle responder closes immediately; a responder that is executing a top-level frame closes its link only after its Return is published. (3) A receiver always consumes a Full mailbox before it honours the closed flags (the 0.17.2 drain rule). (4) Tests: 200 iterations of client shutdown() → server requestStop() with a normal return on the client, and requestStop() called inside a server function returns normally.

## [major] Unregister, guard reset and close() have no defined synchronization with handlers running on mpcabi threads (§6 + §4 (unregister/close vs async handlers))
SCENARIO: (a) A client registers a handler that uses a context object: auto g = remote.registerCallbackWithGuard<OnEvent>('OnEvent', [ctx](CallbackCall&, int e){ ctx->push(e); }), then later runs g.reset(); delete ctx; while server thread E keeps firing. If D_E is inside the handler at that moment, CallbackStore only defers destruction (releasePending) and reset() returns at once, so the handler uses the freed ctx. In 0.17.2 a callback could only run on a thread that was waiting in a call, so reset() outside a call was safe. (b) close() and ~Remote 'stop M and every D_E', which means joining them. A caller that holds a mutex the handler takes deadlocks. If close() or ~Remote runs on D_E itself (the last shared owner is dropped inside a handler, or a facade calls its shutdown from a callback), it joins itself: std::system_error on a noexcept path, then terminate. (c) The same applies to ~Server running on an S_T.
AMENDMENT: Specify that unregisterCallback() and guard reset block until no invocation of that handler is running on another thread. When called from inside that handler, they return at once and the handler is destroyed after it returns (the std::stop_callback rule). close() and ~Remote never join the calling thread: a D_E that closes its own Remote is removed from the join set and exits after its handler returns, and frames in flight on the calling thread unwind with TransportError once the handler returns. Document: do not hold locks your handlers take while calling unregister or close. Tests: unregister racing a firing loop under ASan; close() from inside a synchronous handler (on T) and from inside an asynchronous one (on D_E).

## [major] Release and close paths need the calling thread's link: undefined behaviour during static destruction, exit hangs, loader-lock deadlocks (§4 + §6 (cleanup paths))
SCENARIO: unregisterCallback and guard reset send __mpcabi_release_callback as an ordinary call, so it travels on the calling thread's own link, which is 'created on first use'. (a) Take a facade whose shutdown is not called before exit (a crash path, an early return, a C user who forgets edge_shutdown), with globals like remote-c-abi.md's gEdge or vector_math's gOnRangeGuard and gRemote. At exit, C++ destroys the main thread's thread_local objects, including the §4 link registry, before any static object, so the guard's release touches a destroyed thread_local (UB). (b) On a thread that has no link (a guard moved to a cleanup thread, a destructor run by a pool), each release costs an OpenLink handshake plus a new server thread, and it stalls for up to HandshakeTimeout (10 s) or fails while the listener is stopping. (c) close() inherits the same problems, because today it sends one release RPC per registration (unregisterAllCallbacks). (d) On Windows, a facade DLL's global Remote is destroyed in DLL_PROCESS_DETACH under the loader lock, and joining M or D_E there deadlocks on FreeLibrary. A thread-exit destructor that promotes a weak_ptr can also end up holding the last reference and run ~RemoteCore, which joins, under the loader lock.
AMENDMENT: (1) close() sends no per-callback release: it sets the closed flag in the control block, and the server frees every entry of a closed connection. (2) unregisterCallback and guard reset post the release into the connection control block (a client→server request array plus the server doorbell) and never create a link. (3) The per-thread registry's destructor sets a trivially destructible thread_local 'exiting' flag; any later mpcabi call on that thread throws RpcError('thread is exiting') and never recreates state. (4) The thread-exit path only closes its links (set flags, wake, unmap) and never drops the last RemoteCore reference; it hands that reference to M or to the reaper. (5) Docs: call close() or the facade's shutdown explicitly before process exit or FreeLibrary, and never from DllMain or a static destructor.

## [major] 'Validate, then copy out' lets the peer change header fields between the check and the use (§1 + §5 (receive, D9))
SCENARIO: Suppose receive validates the extents and counts in the shared MessageHeader, then copies using values it reads again from shared memory, or forces NUL termination in place. A buggy or hostile peer that rewrites topBytes, bottomOffset or the copy count, or removes a name's terminator, after validation causes an out-of-bounds memcpy or strlen in the local process. D9 promises exactly this cannot happen, and the static 'malformed fields' test in §10 cannot catch a race.
AMENDMENT: §1/§5: 'Receive: wait for Full (acquire); copy the MessageHeader once into a local object; validate the local copy; copy region bytes using only the validated local extents; force NUL termination on the local copies; never read header fields from shared memory again; then store Empty.' Apply the same snapshot-then-validate rule to link and connection headers at open time and to the control-block request array that M reads. Add a race test under ASan in which a peer thread keeps flipping header fields while the receiver loops.

## [major] Process-wide stub tables silently turn per-connection callback capacity into per-process capacity, and the table's key and size are undefined (§6 (CallbackStubSet table))
SCENARIO: 0.17.2 binds slots per Runtime: there is one CallbackStore per session and the stub resolves its target through Runtime::current(). So vector_math's CallbackStubSet<OnRange, 4U> serves any number of clients, each with up to 4 live callbacks. Under §6, which D6 forces (a pointer must identify one callback in the whole process), those 4 stubs are shared by every connection of every Server in the process. The 5th vector_math client therefore fails in initialize, and a broker with 100 subscribers needs N ≥ 100 while MPCABI_MAX_CALLBACK_SLOT_COUNT is 64. Two cases are undefined. If two Servers declare CallbackStubSet<T, 8> and CallbackStubSet<T, 4>, what is the table size? Registering the same stub address twice would also break 'one pointer, one callback'. And the table is 'keyed by wire type name', but CallbackStub<T, I> only knows T; a proxy process that registers one C type under two names in two registries would share stub functions across two tables.
AMENDMENT: §6: use one constant-initialized template static table per C++ type T, with MPCABI_MAX_CALLBACK_SLOT_COUNT entries, where entry i maps to CallbackStub<T, i>. Allow one wire name per T per process; a second name throws CallbackError when the Server is constructed. CallbackStubSet<T, N> instantiates stubs 0..N-1 and is idempotent across sets (capacity is the largest N). Make the stubs thin thunks into one per-T implementation, so N in the hundreds is cheap, and allow a larger range for the macro. Document in callbacks.md and the migration notes that N is the maximum number of simultaneously registered callbacks of T across all connections and servers in the process. When N is exhausted, registration throws CallbackError naming the wire type, N and the option. Test: N+1 clients each register one callback.

## [major] Released stub entries and trampoline slots are reused, so a kept pointer silently reaches another client or connection (§6 + §8 (entry/slot reuse))
SCENARIO: D6 tells servers they can keep callback pointers. Client A dies and §4 frees its entries. Client B then registers and gets the same entry, so the same function pointer P. The server still holds P on A's behalf and fires it, and B's handler receives A's data. The entry's 'generation' cannot help, because a C function pointer carries no generation, and server code is never told that P died (release and connection close are both internal). get<T>() has the same problem: Remote A closes, Remote B's get<T>('sub') takes the freed slot, and a pointer cached from A now calls B's 'sub' instead of throwing 'closed'.
AMENDMENT: (1) Make the free lists FIFO, reusing the least recently freed entry or slot, so reuse is delayed as long as capacity allows. (2) Add Server::onConnectionClosed(callback(ConnectionId)) and ConnectionId mpcabi::callbackConnection(fnptr), or a per-callback release notification, so servers can purge the pointers they keep. (3) In callbacks.md and manual-stack-calls.md, state that a stub pointer is valid until its client unregisters it or disconnects, that a trampoline is valid until its Remote closes, and that either value may then be reassigned. Test: after A disconnects, a kept pointer returns the fallback rather than calling B's callback, as long as free entries remain.

## [major] The dispatch stack, the per-thread link registry and the last error must live in compiled code, and the spec does not say so (§2, §4, D7 (thread-local state))
SCENARIO: Three pieces of state will naturally become header-inline TLS, like Runtime::threadStates_ today: the §2 (link, side) stack, the §4 thread_local link registry, and detail::lastErrorState(), which is already a function-local static thread_local in a header. When two modules use mpcabi, each gets its own copy. Examples: an exe owns the Remote and a handler in a plugin DLL calls a trampoline or currentStackPointer; or mpcabi is linked statically into two DLLs (recorded decision 8 targets facade DLLs). The handler's nested call then sees an empty dispatch stack and opens a top-level link, so it runs on a new server thread while S_T waits inside the callback; if the outer server function holds a lock, this deadlocks. currentStackPointer throws, and mpcabi_last_error_code(), compiled into mpcabi_os, never sees errors set by header code in the facade DLL. This breaks D7's own rule.
AMENDMENT: List every process-wide and thread-local state and where it lives. The dispatch stack, the link registry and the last error become exported functions in compiled mpcabi (src/thread, src/c_api) that return references. Trampoline pools and stub tables are per module by design and documented as such. State the limitation: uniqueness across modules requires mpcabi built as a shared library; with a static mpcabi in several DLLs, nested calls that cross a module boundary open new links. Test with BUILD_SHARED_LIBS: a handler in a shared library calls a trampoline inside a synchronous callback and runs on the same server thread (checked by thread id), and a last error set by a stub is visible through mpcabi_last_error_code().

## [major] The error model is incoherent across trampolines, stubs, handlers, sync/OS exceptions and C codes (§3, §6, §7, §8 (error contract))
SCENARIO: (a) When a client handler throws, dispatchHandler sets the last error on the client thread, usually an internal D_E that nobody can query, and returns TReturn{}. The server stub sees a normal Return, so no CallbackPolicy runs and no last error is set on the server thread. (b) CallbackPolicy::onFailure(const char*) always records RuntimeError, and a user specialization may skip setLastError. So 'fallback value plus last error' depends on user code, and closed, limit and timeout failures look identical. (c) get<T>() trampolines throw through C function-pointer types, and a noexcept T cannot even be instantiated (only the non-noexcept specialization exists). Recorded decision 13 ('noexcept decides') is missing from §8, and D5 adds new throwing paths to every first call on a thread. (d) SharedStateAbandoned/SharedSyncError and os::Error (shared memory or event creation failing during OpenLink) do not derive from RpcError, so a facade's catch (const mpcabi::RpcError&) lets them cross a C boundary. (e) A closed connection is reported as RpcError when detected before sending (§8) but as TransportError during a call (§4). (f) §3's 'fails the call with RpcError' cannot happen in the callback direction, where the stub is noexcept. (g) There is no C code for abandoned shared state or for a closed connection, and whether success clears the last error is unspecified (0.17.2 SharedChannel::send cleared it).
AMENDMENT: Add an 'Error contract' section with one table. For each case (peer dead or closed, local close, limit exhausted, handshake or attach timeout, remote function threw, client handler threw, protocol violation, abandoned shared state), give the exception thrown, the noexcept trampoline or stub result, the last-error code and the C status. Rules: (1) Every C++ exception from an rpc entry point derives from RpcError: TransportError for closed, dead, abandoned, protocol and timeout cases, with os and thread exceptions translated at the rpc boundary. (2) Handler exceptions travel back as Failure, and the stub applies CallbackPolicy on the calling thread. (3) The stub sets the last error, with a code, before calling the policy, which only picks the value: onFailure(LastErrorCode, const char*). (4) get<T>() accepts a noexcept T; such a trampoline never throws and returns the policy value plus a last error. (5) The last error is set on failure only and never cleared implicitly. (6) Append mpcabi_error_abandoned and mpcabi_error_closed (and a matching heap status) and extend test_c_abi_contract.

## [major] The §6 C-string rule reads past binary const char* buffers, breaks char* handlers silently, and contradicts recorded decision 15 (§6 (C strings))
SCENARIO: (a) Take a callback void (*on_token)(const char* s, size_t len) where s points into the middle of a larger buffer (parser tokens, string views) or into an unterminated buffer. The stub calls strlen() on server memory beyond what the user passed, so mpcabi itself reads user payload, against D9. It then copies up to the free stack space: large inputs make the callback fail with the fallback value, small ones may crash. (b) 0.17.2 also copied char*. A handler such as [](CallbackCall& c, char* t){ std::puts(c.resolveNullTerminated(t)); } still compiles, but with no copy attached tryResolveNullTerminated returns the raw server address and the client crashes. (c) The rule 'points into a registered shared heap' requires rpc to query heap state, while mpcabi_heap links mpcabi_rpc, which creates a dependency cycle. (d) decisions-and-open-issues.md #15 says never copy implicitly, callbacks included.
AMENDMENT: §6: no implicit copy for any pointer type (decision 15). Offer an opt-in per parameter, such as a CString adapter or CallbackStubSet<T, N>{'name', CopyCString<0>{}}, bounded by stack space and failing with code Exhausted. resolveNullTerminated and resolveBuffer no longer fall back silently: they return nullptr or throw when no copy exists, unless given a heap handle that contains the address (resolve(p, heap)). Raw access is spelled out explicitly (call.raw(p)). If the shared-heap check stays, move the address-range registry down to mpcabi_os and let the heap register into it. Add a migration note and a sharp-bits entry.

## [major] Liveness: nobody owns connection-level checks, and pid probes are wrong in common deployments (§4 (liveness and reaping))
SCENARIO: (a) Only threads blocked in a wait check liveness. A client can register callbacks from a short-lived thread, make its calls from transient threads, and die at a moment when none of its S_T threads is alive. Nothing on the server ever notices, so its process-wide stub entries (see the stub-table issue) and its control block leak until the server restarts, and repeated crashes exhaust callback capacity. Separately, reaping that joins S_T threads still running user functions must not run on the accept thread. (b) kill(pid,0) is fooled by pid reuse and is wrong across PID namespaces: client and server containers that share /dev/shm get ESRCH and break links at once. On Windows, OpenProcess(SYNCHRONIZE) can be denied when the peer is a service running under another account (the README's supervision and device-owner use cases), and the spec says neither 'treat as dead' nor 'ignore'. (c) A peer that is alive but hung is never detected: calls and callbacks block forever, and so does the server thread E that fired a callback. (d) Once a peer is known to be dead, later calls should fail immediately.
AMENDMENT: §4: the accept thread, or one monitor thread per Server, waits on its doorbell with the liveness period as timeout and checks every connection each period. Reaping frees entries at once, joins only S_T threads that have already exited, and never blocks accept. Use a liveness primitive that works across user accounts and PID namespaces: on Linux, an OFD lock on the connection object held for the connection's lifetime; on Windows, the process handle, falling back to an abandoned named mutex held by a long-lived thread. Otherwise use WP1's pid plus start-time ProcessWatch. If no mechanism works, fail connect explicitly. Document that there is no per-call timeout, that hung peers block indefinitely, and that once a connection is dead every later call fails immediately with TransportError.

## [major] Per-thread links: thread pools and cross-client callbacks hit MPCABI_MAX_LINKS_PER_CONNECTION, and no link can be released (§3, §4 (D5 resources))
SCENARIO: (a) A client calls one Remote from a 128-thread pool, or from std::async spawning a thread per task. The 65th distinct thread fails. Each churned thread costs an OpenLink round trip, a server thread and 4 × StackBytes of shared memory. On Windows that memory is committed by CreateFileMappingA (SEC_COMMIT), so StackBytes{2 MiB} costs 8 MiB of commit per link. (b) Pub/sub: the S_T threads serving client 1 fire client 2's callback, and every (server thread, client) pair creates a callback link and a D thread in client 2. With 10 clients × 8 threads publishing, each subscriber gets 80 D threads; past 64 the publisher's stub silently returns the fallback. (c) The first call on any thread can now fail or stall: all listener slots busy (polling up to HandshakeTimeout), the listener stopping, or thread creation failing.
AMENDMENT: Add Remote::releaseCurrentThread(), which closes the caller's call link to that connection, and a server-side mpcabi::releaseCallbackLinks() for the calling thread. Optionally reclaim idle callback links in LRU order when the limit is reached; only E initiates on its own link, so an Idle/Busy/Closing CAS is enough. Document the per-link cost (threads, 4 × StackBytes, Windows commit), that the server decides how many client threads exist, and that HandshakeTimeout now also bounds each thread's first call (TransportError 'link setup timed out'). A thread-creation failure fails only that request, never the accept loop. Add Server::stats() and Remote::stats() (connections, links, threads). Test: 65 threads produce an error naming the option, and releaseCurrentThread() frees a slot.

## [major] The fingerprint's scope is undefined, a mismatch cannot be diagnosed, and the heap layout is not covered (§5 + §9 (limits fingerprint))
SCENARIO: The spec fingerprints 'every compile-time limit that affects layout'. If that covers local-only limits (function count, trampolines, callback types, slots and objects, frame depth, fault-mapped heaps), a client built with more trampolines is refused by a server it is wire-compatible with, and separately shipped facade binaries must be rebuilt in lockstep. If it excludes them, it must still cover MAX_LINKS_PER_CONNECTION (the control-block request array), MAX_CALLBACK_POINTER_COPY_COUNT (in MessageHeader), MAX_FUNCTION_NAME_BYTES, MAX_OBJECT_NAME_BYTES (published link names) and MaxCallbackTypeNameBytes. Either way, a hash mismatch cannot tell the user which option differs. The heap is outside the RPC attach. HeapControlBlock::segments[MaxHeapSegmentCount] and SegmentRecord::name[MaxHeapNameBytes] change size with MPCABI_MAX_HEAP_SEGMENT_COUNT and MPCABI_MAX_OBJECT_NAME_BYTES, yet HeapLayoutVersion stays 1 and the open path checks only that version. A client built with 32 segments that opens a 256-segment heap then indexes past its arrays or faults on segments 32 and above.
AMENDMENT: Store the individual wire-relevant values, one uint32 each, in the connection control block and the link header. The opener compares each one and throws TransportError with ProtocolMismatch, naming the option, for example 'MPCABI_MAX_FUNCTION_NAME_BYTES: server 128, client 64'. Exclude local-only limits explicitly. Add include/mpcabi/heap/** and src/heap/** to the scope: bump HeapLayoutVersion, store the segment count and name size in the heap control block, and validate both on open with named errors. Tests: a different MAX_FUNCTION_NAME_BYTES fails to connect and names the option; a different MAX_TRAMPOLINES_PER_SIGNATURE still connects.

## [major] Removed APIs are not listed, and the flagship facade has no replacement for ManualCall(remote.runtime()) (§8 (migration: source breaks))
SCENARIO: examples/vector_math/vector_math_remote.cpp (open_vector, sum_buffer, write_at, copy_range_to_buffer) and benchmarks/rpc_benchmark.cpp build ManualCall<R>{remote().runtime(), name}. The tests use Server::runtimeHandle(), Runtime, get<T, 1U> and QueueCapacity. With Runtime gone, the spec gives no public way to construct a ManualCall. The public types used by custom IpcTypeTraits also lose their Runtime parameter with no stated replacement: CallWriter and CallReader(…, Runtime*), CallWriter::runtime(), CallbackCall(Runtime&, …), FunctionDispatch and CallbackObjectDispatch. Also unlisted: SharedPriorityMutex* is renamed and its lock() now throws; ThreadContext, LogicalThreadId and ConversationId; MessageKind::Stop; SharedChannel; WireMessage; Listener(queueCapacity); ClientConnector::queueCapacity(). Finally, MaxStackBytes grows from 64 KiB to 16 MiB, so any std::array<unsigned char, MaxStackBytes> or default SharedStack{} becomes 16 MiB, and SharedStack::Storage zero-fills MaxStackBytes on every construction.
AMENDMENT: Add an old-to-new migration table to the spec and the CHANGELOG. Specify ManualCall<R>(Remote&, const char* name), or remote.manualCall<R>(name), bound to the calling thread's link when invoke() runs. CallWriter and CallReader take an opaque detail::CallContext*, and runtime() is removed. For removed template parameters, give a targeted compile error without keeping the old behaviour (consistent with decision 12): template <class T, std::size_t TSlot> T get(const char*) { static_assert(TSlot != TSlot, 'TSlot was removed in 0.18: get<T>() gives each (connection, name) its own trampoline'); }. SharedStack defaults to DefaultStackBytes, sizes its storage by capacity and does not zero-fill it.

## [major] Silent behaviour changes need migration notes and normative documented guarantees (§2/§8 behaviour + docs)
SCENARIO: Code that still compiles behaves differently. (1) One client's server functions now run concurrently, where 0.17.2 serialized them on a single session thread. vector_math's engine has no locks and races when a client calls write_at and length from two threads. Server thread_local state is now per client thread, and its destructors run when that client thread exits. (2) Calls made inside an async callback run re-entrantly on the user's own server thread E. (3) Callbacks run on the calling thread (sync) or on mpcabi threads (async), concurrently across server threads. (4) Registering the same lvalue handler twice no longer returns a shared pointer, so the ReusesCallbackSlotForSameLvalueCallable* tests invert. (5) The Server copies the FunctionCollection at construction, so later bind() calls are ignored. (6) POSIX mutexes lose priority inheritance by default. (7) Callback copy-back now writes into server memory. (8) A protocol 5 peer cannot talk to 0.17.2. synchronization.md declares itself normative and becomes false.
AMENDMENT: Add a 'Behaviour changes' list to the spec and the CHANGELOG. Require the docs to state normatively: the thread map; re-entrancy depth; pointer lifetimes (see the reuse issue); unregister and close blocking rules (see the unregister/close issue); failure semantics (TransportError means the outcome is unknown); liveness bounds and hung-peer behaviour; per-link cost; trust (D9: metadata is validated, payloads and pointers are forwarded raw); configuration (limits identical in every TU and module, wire values checked at attach); fork unsupported. The thread map rules are: a top-level call runs on the dedicated server thread of its client thread, one per connection, stable while the link lives; a call made inside a callback runs on the thread waiting in that callback; a sync callback runs on the calling client thread; an async callback runs on one dedicated client thread per firing server thread, FIFO per server thread and concurrent across them. Replace synchronization.md's model in the same change.

## [major] mpcabi now creates the threads that run user code but offers no start/stop hooks or thread attributes (§3 + §8 (mpcabi-created threads))
SCENARIO: Async callbacks run on D_E threads created by M, and server functions run on S_T threads, one per client thread. Facades over COM-based SDKs need CoInitializeEx on those threads; JNI hosts need AttachCurrentThread; CUDA device owners (a README use case) need cudaSetDevice per thread; real-time users need priority and affinity; and deep re-entrancy needs a stack size, which std::thread cannot set (the Windows default is 1 MiB). POSIX daemons that block signals get process-directed signals delivered to M or D_E, because those threads inherit the mask of whichever thread registered the first callback. In 0.17.2 client callbacks ran on the user's own thread, so none of this was needed.
AMENDMENT: Add ThreadOptions{stackBytes, namePrefix, onStart(void*), onExit(void*), user}, accepted by Server and by Rpc::connect and applied to the accept thread, S_T, M and D_E. onStart runs before a thread handles its first message and onExit after its last. Internal threads are created with asynchronous signals blocked (pthread_sigmask) and are named (for example mpcabi-st, mpcabi-cb).

## [major] §10 does not fully prove D1, D2, D4, D7, D8 or D9, and existing guarantees disappear without a decision (§10 (tests))
SCENARIO: D4: '2000 noop() well under 2 s' only catches a sleep of about 1 ms; a yield or spin poll, or a 100 µs sleep, passes, and the idle M, D_E and accept threads are never measured. D2: nothing proves that only the used bytes are copied; a full-region copy or zero-fill passes at 64 KiB. D1: a single option is exercised, with no attach-mismatch test and no ODR guard. D7 and D8 have no tests at all. D9 has one generic test, with no per-field cases and no race. 'The server thread exits' and 'reaps the dead connection' cannot be observed without an introspection API. Several existing tests lose their subject and the spec does not say what happens to them: ServerKeepsAcceptingWhenOneSessionMutexOwnerDies, RejectsQueueCapacityMismatch, ServerRuntimeHandleKeepsRuntimeAliveAfterSessionReap, RuntimeStopCanBeRequestedConcurrently, ClosingReplacedFunctionPointerOwnerDoesNotClearNewBinding, ReusesCallbackSlotForSameLvalueCallable*, CallbackStubWithoutRuntimeUsesFailurePolicy.
AMENDMENT: Add these tests. D4: a call blocked for 1 s in the server costs the client under 20 ms of CPU, and an idle connected pair with M running uses under 50 ms of CPU over 2 s. D2: 2000 noop() calls with StackBytes = MPCABI_MAX_STACK_BYTES finish within 1.5× the 64 KiB time. D1: a wire-value mismatch fails and names the option; a local-only mismatch connects; a conflicting -D hits the #error; plus the separately configured small-limit build. D7: the two-module test from the thread-local-state issue. D8: when the heap lock owner is killed, the other process gets the abandoned error; the listener survives a killed client; a waiter killed inside a condition-variable wait does not block notifyAll. D9: one test per field class, plus a header-flipping race under ASan. Also add tests for the shutdown drain, unregister racing a firing loop, N+1 callback clients, the link limit, and a handler exception producing the fallback plus a last error on the server. Add Server::stats() as the observation hook, and state what happens to every existing rpc and multiprocess test.

## [minor] The §9 table is incomplete and lacks range rules (§9 (table))
SCENARIO: Missing macros: MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT (used in MessageHeader), MPCABI_POSIX_PRIORITY_INHERITANCE (§7), and WP1's MPCABI_MAX_CONDITION_WAITERS. Nothing stops MPCABI_MAX_FUNCTION_NAME_BYTES=16, yet '__mpcabi_materialize_callback' (30 bytes with its NUL) must fit. With MPCABI_MAX_OBJECT_NAME_BYTES=128, a 127-byte endpoint yields derived names (endpoint + '.session.N', link and event suffixes) longer than MaxEndpointNameBytes (128) and MaxSharedSyncNameBytes (128). MAX_STACK_BYTES must fit the uint32 stackBytes wire fields. MAX_TRAMPOLINES_PER_SIGNATURE = 32 is below MAX_FUNCTION_COUNT = 256, although recorded decision 1 says the get<T>() cap follows MaxFunctionCount; 40 getters of type int(*)(handle) cannot all be bound. LIVENESS_PERIOD_MS is a timing knob, not a limit. PRIORITY_INHERITANCE only affects mutexes initialized by a process whose mpcabi was built with it.
AMENDMENT: Make §9 the single authoritative list, with columns: default, old value, class (wire, compiled library, header-only), valid range, exhaustion error, checked at attach. Add the missing macros. static_assert MAX_FUNCTION_NAME_BYTES ≥ 32 and MAX_STACK_BYTES ≤ UINT32_MAX. Derive internal object names from a short server-generated token rather than the user's endpoint, or reject endpoints longer than MAX_OBJECT_NAME_BYTES minus the longest suffix. Default the trampoline pool to MAX_FUNCTION_COUNT, implemented with thin thunks. Make the liveness period a runtime option. Document PRIORITY_INHERITANCE as a property of the mpcabi build of the process that creates the mutex.

## [minor] Remote's own API is now shared across threads, but its thread-safety, state and fork behaviour are unspecified (§8 (Remote API))
SCENARIO: D5 invites sharing one Remote across many threads. In 0.17.2, Remote::get mutates resetters_ without a lock, and registerCallback writes registry_ before taking callbackRegistrationsMutex_, so concurrent get, registerCallback and close race. A facade has no way to ask whether the connection is still alive. After fork() the child inherits the forking thread's link and the shared mappings, so a call from the child becomes a second producer on the parent's single-producer mailbox.
AMENDMENT: §8: state that all Remote member functions are thread-safe and that close() is idempotent and may race with calls. Add bool Remote::isOpen() const noexcept. RemoteCore and Server record the creating pid; use from any other pid throws RpcError('used after fork'). Document both, and test concurrent get, registerCallback and close from 8 threads.

## [minor] D4 is violated by the 'existing control plane' that §3 reuses (§3 + D4)
SCENARIO: ClientConnector::initializeIfNeeded, SharedChannel::waitUntilInitialized and ClientConnector::allocateSlot all loop on detail::sleepBeforeHandshakeRetry. §3 keeps that listener and now puts it on every new thread's first call. When all 64 slots are busy, for example during a burst of new threads or clients, callers poll with sleeps.
AMENDMENT: §3: replace those loops with SharedWaitWord waits, one on the initState word and one on a slot-free word, or move OpenLink off the listener (simplification 3). State explicitly that D4 also covers setup and handshake waits.

## [simplify] §4 / §9
CURRENT: MPCABI_LIVENESS_PERIOD_MS is a compile-time macro: one more ODR-relevant knob, and the test 'TransportError within about 2 periods' needs 2 s.
SIMPLER: Make it a runtime LivenessPeriod strong type, like HandshakeTimeout, on Server and Rpc::connect (default 1000 ms), or an internal constant. There is no macro and no ODR exposure, and tests can use 50 ms.

## [simplify] §5 / §9
CURRENT: A hash fingerprint over every limit that affects layout, checked at attach.
SIMPLER: Store the few wire-relevant values as plain uint32 fields in the connection and link headers, compare each, and report the differing option by name. This is less code, failures can be diagnosed, and local-only limits stay free per binary.

## [simplify] §3
CURRENT: Two ways to create links: call links via OpenLink through the listener (mutex, slots, accept thread), and callback links via the connection control block plus M.
SIMPLER: Use one symmetric path. The initiator posts a request into the connection control block (one request array per direction) and rings the peer's doorbell. On the server that is a single server-wide wait word watched by the accept thread, written without any lock; on the client it is M's word. The listener then handles connect only, so a stopped listener can still serve new threads of existing clients (graceful drain), and the listener lock leaves the per-thread path.

## [simplify] §7
CURRENT: A rewritten cross-process SharedConditionVariable (sequence word plus futex, or a generation-counted semaphore on Windows) whose only transport user is the listener.
SIMPLER: Make the listener lock-free with CAS slot states and per-slot SharedWaitWords. The transport then needs only SharedWaitWord and the heap only SharedMutex, so the condition variable can be dropped, or kept as an optional public utility.

## [simplify] §8
CURRENT: A precomputed FNV-1a hash per FunctionCollection entry, compared before strncmp.
SIMPLER: Keep a plain strncmp scan; 256 entries at most is noise next to a cross-process round trip. Alternatively, resolve the name to an index once per (trampoline, connection) on the first call and send the index, which also removes the 128-byte name from every message.

## [simplify] §6
CURRENT: One process-wide table per callback type, 'created on first use, one table per module', sized by each CallbackStubSet<T, N>.
SIMPLER: Use a constant-initialized template static array per T (static inline Entry entries[MPCABI_MAX_CALLBACK_SLOT_COUNT]), where entry i maps to CallbackStub<T, i>. There is no lazy creation, no function-local static and no rule for mismatched N values; N only bounds which stubs get instantiated.

## [simplify] §3
CURRENT: M exists only once a callback has been registered, plus a 'client has no M → fallback' failure path.
SIMPLER: Start M at the first registration and keep it until close(). The no-M branch can never be reached, because a stub entry only exists for a registered callback, so it can be deleted.

## [simplify] §4 / §6
CURRENT: close() releases each callback with its own __mpcabi_release_callback RPC (0.17.2 unregisterAllCallbacks), which now needs a link on the closing thread.
SIMPLER: close() only sets the closed flag in the control block, and the server frees every entry of a closed connection, which the spec already requires. Individual unregisters are posted to the control block, so no link is needed for either.

## [simplify] §8 / §9
CURRENT: A separate MPCABI_MAX_TRAMPOLINES_PER_SIGNATURE macro with default 32.
SIMPLER: Size each per-signature pool by MPCABI_MAX_FUNCTION_COUNT (recorded decision 1), using thin thunks that forward (index, args) to one implementation per signature. That is one macro fewer, and the pool can never be smaller than the server's function table.

## [simplify] §1 / §5
CURRENT: Each mailbox holds region[2][stackBytes], so a link costs 4 × stackBytes, all committed up front on Windows.
SIMPLER: Optional: give each mailbox one region and write the reply's return value into the free middle of the returned-argument extents, failing with StackError when arguments plus return value exceed StackBytes. This halves shared memory and Windows commit per link, at the cost of that new limit.


# critic:platform

OVERALL: The core design is sound on both platforms: each client thread is paired 1:1 with a server thread over single-slot mailboxes, woken by a futex or auto-reset event per direction. But the spec leaves the platform contracts unwritten, and several of them fail as written.

There is one blocker. Throwing on owner death collides with noexcept lock sites: the LockGuard constructor, the Listener methods and SharedHeap::free. It also poisons the listener forever. One crashed client then either terminates the server or blocks every future link.

The main majors:
- waited words that close does not change, so futex wakeups are lost;
- links unmapped while still in use;
- pid-based liveness (zombies, PID reuse, PID namespaces);
- fixed names and recycled connection ids after crashes;
- silent name truncation;
- per-link commit, tmpfs and fd exhaustion;
- SharedStack sized by the 16 MiB bound, making every call allocate and zero ~80 MiB;
- library-thread lifecycle: self-join, reaping and caps;
- per-module state and ODR merging under D7;
- exit and unload ordering;
- double-fetch validation of shared memory;
- stub-slot aliasing.

The largest simplification is to drop SharedConditionVariable, SharedEvent and the listener mutex. Every transport wait can then be a single-waiter SharedWaitWord, SharedMutex is used only by the heap, and one link-creation path serves both directions.

Outside this lens, two conflicts with decisions-and-open-issues.md: §6's implicit const char* copy contradicts decision 15, and §8's trampolines that throw after close contradict decision 13.

## [blocker] Throwing on EOWNERDEAD/WAIT_ABANDONED terminates surviving processes and permanently disables the listener (7 (SharedMutex), 3, 10)
SCENARIO: A client holds the listener mutex when it is SIGKILLed, or when it calls exit() while one of its threads is inside the lock. Under §3, every new client thread's first call goes through the listener (OpenLink). This window is therefore hit by ordinary client crashes during thread start-up, not only during connect. The server's next lock returns EOWNERDEAD. §7 then poisons the mutex and makes every later lock throw.

Every lock site runs inside noexcept code:
- LockGuard's constructor is noexcept (include/mpcabi/thread/local_mutex.hpp:52).
- Listener::accept, tryAccept, tryCompleteAccept and rejectAccept are noexcept (listener.hpp:239/262/278/299).

The throw therefore becomes std::terminate in the server. WP1's 'lock() is no longer noexcept' does not fix this, because the guard and the callers are still noexcept.

Even with every noexcept removed, the listener stays poisoned for good. No new connection can be made, and no existing client can open a new call link. This contradicts §10 ('server keeps serving others') and the existing test ServerKeepsAcceptingWhenOneSessionMutexOwnerDies (tests/test_multiprocess.cpp:206).

The heap has the same problem. If a client dies inside SharedHeap::malloc, the next SharedHeap::free (noexcept, src/heap/shared_heap.cpp:612) in the server or in any other client calls std::terminate. A throwing malloc also contradicts the heap's C semantics (decision 17).
AMENDMENT: SharedMutexRef::lock():
- Make it non-throwing and [[nodiscard]], returning {Acquired, OwnerDied, Poisoned}.
- Remove LockGuard<SharedMutexRef> and add a guard that exposes the result.

Listener: use no cross-process mutex at all (CAS slots, see simplifications). If a mutex is kept, recover on OwnerDied instead of poisoning:
- free every slot whose requester is dead or that is in Requested/Creating;
- call pthread_mutex_consistent (on Windows, just continue).

Heap: poison on owner death.
- POSIX: unlock without consistent, so the mutex becomes ENOTRECOVERABLE.
- Windows: set the poisoned flag before ReleaseMutex.
- Report poisoning as malloc → nullptr plus last error, and free → no-op plus last error.
- Never throw from free, from a destructor or from any noexcept path.

§10: kill a client inside OpenLink and inside heap malloc. The server must keep accepting, and no other process may terminate.

## [major] Close, stop and link-request events do not change the futex word, so wakeups are lost and only the liveness timeout recovers them (1 (Mailbox), 3 (control block), 7 (SharedWaitWord))
SCENARIO: The receiver loads state==Empty, checks the LinkHeader closed flags (0), then calls FUTEX_WAIT(&state, Empty). Another thread runs Remote::close(), which sets the closed flag and calls FUTEX_WAKE between that check and the FUTEX_WAIT. The wake finds no waiter. FUTEX_WAIT then sleeps, because the word is still Empty.

The waiter stays asleep until MPCABI_LIVENESS_PERIOD_MS expires. Remote::close, requestStop, thread-exit teardown and the joins behind them each stall by one period per affected waiter. If a user raises the period to reduce idle wakeups, this becomes a long hang.

The same thing happens if M treats the control-block 'wait word' as a flag and resets it after scanning: a request published in between is missed. E then waits the full handshake timeout and the async callback returns the fallback value.

On receive, a plain 'store Empty' can also overwrite a concurrent Closed.
AMENDMENT: Add an invariant to §7: every event a waiter must observe changes the waited word itself.

Mailbox state ∈ {Empty, Full, Closed}:
- send = CAS Empty→Full (failure means closed or a protocol violation);
- receive completion = CAS Full→Empty;
- close = exchange(Closed) on both direction words, then wake(INT_MAX) (on Windows, SetEvent on both).

Doorbells (control block, listener) are monotonically increasing 32-bit sequences:
- the waiter reads the sequence before scanning and waits on that value;
- the waker writes its entry, then fetch_adds, then wakes.

Control-block request entries are claimed by CAS. The array is sized to MPCABI_MAX_LINKS_PER_CONNECTION so it is never full.

## [major] Closing a connection can unmap links and close event handles that other threads are still using (4 (closing), 8 (RemoteCore), 5 (Windows handles))
SCENARIO: Thread A is blocked in a call: in FUTEX_WAIT on its mailbox word, or in the middle of copying a 1 MiB reply. Thread B calls Remote::close(). Per §4 it 'closes every link'. The core is the only strong owner, because the thread_local registry holds weak references, so the link is unmapped.

When A wakes and reads the state word, closed flag or payload, it gets SIGSEGV, or reads whatever has been mapped at that address since.

On Windows, closing a cached event handle while another thread waits on it is undefined behaviour (WaitForSingleObject documentation).

The same happens on the server when a dead client's connection is reaped while an S_T is mid-dispatch, and when the client core stops D_E. §4 itself requires in-flight calls to 'fail with TransportError', which needs the memory to still be mapped.
AMENDMENT: Define 'close' as: publish Closed and wake. Never munmap or CloseHandle at that point.

A link's mapping and handles are released only when its last strong reference drops. Every operation on a link (send, wait, dispatch, stub path, registry destructor) first takes a shared_ptr<Link> and a shared_ptr to the RemoteCore/ServerConnection, and holds them until it returns.

Registry entries are keyed by connection id, not by the RemoteCore address. Entries pointing at closed links are pruned lazily by the owner.

## [major] kill(pid,0) liveness fails on zombies, PID reuse and PID namespaces, and nothing checks connections that have no links (4 (liveness))
SCENARIO: 1. Zombie. In the README's 'service supervision' case, the client spawned the server as its child. The server crashes and stays a zombie until the supervisor calls waitpid, but the supervisor's thread is the one blocked in the call. kill(pid,0) returns 0 for a zombie, so the call never fails: deadlock. The §10 test hangs the same way if the child is killed, or crashes, while nobody reaps it.

2. PID reuse. If a dead client's pid is recycled, the server never reaps its S_T threads, links or stub entries. If a dead server's pid is recycled, the client waits forever.

3. PID namespaces. Containers in a Kubernetes pod share IPC and /dev/shm but not PIDs, so a pid written by the peer means nothing locally.
- If that pid does not exist locally, kill returns ESRCH and connections are torn down after one idle second.
- If both main processes are pid 1, kill(1,0) hits the local process and the peer is never seen as dead.

4. Windows. OpenProcess on a pid read from shared memory can open a recycled pid if it runs after the peer could have died. It is denied for a peer that is another user, a service or elevated, and the spec does not say what happens then.

5. Connections without links. Liveness runs only at wait sites. Suppose a client's calling threads have all exited (no links, no S_T), and the client process then dies while its main thread still holds the Remote. Nothing on the server checks this connection. Its control block, process handle and callback stub entries leak, and the stub table eventually runs out.

The WP1 brief's start-time token fixes PID reuse only: a zombie keeps its /proc entry and start time.
AMENDMENT: Linux: base process liveness on a lock, not a pid.
- Each side holds an F_OFD_SETLK write lock on its own byte of the connection control-block fd for the connection's lifetime. That fd stays open, O_CLOEXEC.
- The peer probes with F_OFD_GETLK; F_UNLCK means dead.
- The kernel drops the lock at exit, before the zombie state, and the check is unaffected by PID reuse and namespaces.
- pidfd_open + poll is acceptable only when both sides' /proc/self/ns/pid inodes match (exchange them at connect).

Windows:
- Open the peer's process handle before sending the message the peer must answer. The peer's reply proves the handle refers to the peer.
- Specify the access-denied case: either fail the connect with a clear error, or disable liveness explicitly.

Give connection-level liveness an owner:
- server: the accept thread probes every connection on each tick, tears down dead ones, and publishes Closed on all their links;
- client: M, or the next call.

§10: add 'kill without reaping' and 'peer in a different PID namespace'.

## [major] After a server crash the server cannot restart: fixed names, connection ids that restart at 1, and no unlink-after-attach (3, 4, 5 (naming, cleanup, restart))
SCENARIO: Linux:
- After a server crash, /dev/shm keeps <ep>.listener plus every link and control-block object.
- On restart, Listener uses createNew (O_EXCL, listener.hpp:218), gets EEXIST, and the server cannot start until someone cleans up by hand. The tests already call unlinkSharedMemoryObjectsWithPrefix after terminate (test_multiprocess.cpp:216-217).
- Even with the listener fixed, nextSessionId restarts at 1 (listener.hpp:203). New link names then collide with the leftovers and every connection fails with EEXIST.
- Leftovers also keep their touched pages in RAM-backed tmpfs, which is 64 MiB by default under Docker.

Windows:
- A name disappears only when its last handle closes.
- Under §3, clients keep the listener open for OpenLink, so any old client still running keeps 'Local\<ep>.listener.<size>' alive. The restarted server's createNew fails with ERROR_ALREADY_EXISTS.
- A naive takeover would let an old client's OpenLink(conn 3) attach to the new instance's unrelated connection 3.
AMENDMENT: Instance nonce:
- Generate a random 64-bit nonce per server instance. Put it in every derived name and in every request, and reject mismatches.
- Connection ids are unique per instance.

Linux: shm_unlink link and control-block objects as soon as the peer has attached (the mappings survive). On attach timeout, publish Closed, then unlink.

Listener:
- Give it a fixed-layout header {magic, protocol, fingerprint, nonce, owner liveness token}.
- On create, if the object exists and its owner is dead (issue 4's mechanism): on Linux, unlink and recreate; on Windows, take it over in place with a new nonce.
- If the owner is alive, fail with 'endpoint in use'.
- On takeover, sweep /dev/shm/<ep>.* objects that carry a different nonce.

## [major] Derived object names overflow the name limit, and the existing helpers truncate them silently into collisions (5, 7, 9 (MPCABI_MAX_OBJECT_NAME_BYTES))
SCENARIO: Derived names are validated against the same limit as the endpoint (isValidObjectName, include/mpcabi/os/name.hpp:34). Today a 90-character endpoint passes checkedEndpointName, but '<ep>.listener' is then rejected inside createNew. With per-link suffixes, long endpoints will fail at the first call instead of at construction.

Where names are copied into fixed buffers, the existing helpers truncate them without error:
- copyDerivedSharedSyncName into 128 bytes (src/thread/windows/shared_sync.cpp:53);
- StaticString<192> in localName and normalizeName (src/os/windows/shared_memory.cpp:54, src/os/posix/shared_memory.cpp:24).

With a 127-character endpoint, the two mailbox event names ('…mbox0' and '…mbox1') truncate to the same string, so both mailboxes share one auto-reset event. A SetEvent meant for S_T is then consumed by T, and each lost wakeup costs a liveness period. The same truncation can make two links alias one section.

Windows keeps sections, events and mutexes in a single namespace, so two derived names that are equal make CreateEvent fail with ERROR_INVALID_HANDLE.
AMENDMENT: Name budget:
- Endpoint budget = MPCABI_MAX_OBJECT_NAME_BYTES, plus a fixed MaxDerivedSuffixBytes.
- The suffix budget covers nonce, connection id, link index, role, a type tag (.sec/.evt/.mtx), Windows 'Local\' and the size suffix.
- static_assert that the total is ≤ 255 (NAME_MAX) and ≤ MAX_PATH.
- Validate the endpoint once, in the Server and connect constructors.

Name builders fail on overflow. Remove the truncating copies for object names.

Derive names locally from those components, and stop storing kernel-object names in shared memory (SharedMutexWord::name, semaphoreName). This also removes peer-chosen object names and a D9 validation surface.

## [major] Per-link memory: full commit charge on Windows, SIGBUS on a full tmpfs on Linux, and one fd per link (1, 5, 9 (per-link memory))
SCENARIO: Size: a link is 2 mailboxes × (≈1.2 KiB header + 2×stackBytes), about 4×stackBytes. That is 258 KiB at 64 KiB, 8 MiB in the 2 MiB test, and 64 MiB at the 16 MiB bound. A connection can have 64 links per direction.

Windows:
- Pagefile-backed sections are SEC_COMMIT, so the whole size is charged to the system commit limit at CreateFileMapping, whatever 'copy only the bytes in use' does.
- 32 client threads at StackBytes{16 MiB} need 2 GiB. 128 links need 8 GiB per connection.
- At the commit limit, allocations fail across the whole system, not only in mpcabi.

Linux:
- ftruncate creates a sparse tmpfs object.
- When /dev/shm is full (Docker's default is 64 MiB), the first write to an untouched page during a call raises SIGBUS, and the process dies. The heap's signal hook only handles heap windows.
- Touched pages are never released while the link lives.

fds:
- POSIX SharedMemory keeps the fd open for the mapping's lifetime (src/os/posix/shared_memory.cpp:194), so there is one fd per link side.
- With the default soft RLIMIT_NOFILE of 1024, a server with about 1000 links (16 clients × 64 threads) gets EMFILE, and every new link fails.
AMENDMENT: - Use the halved layout (see simplifications) and document the per-link formula.
- Linux: posix_fallocate the link at creation, so a full /dev/shm becomes an RpcError at link creation instead of a SIGBUS during a call. Document --shm-size.
- Windows: the spec must pick one. Either accept the full commit charge and document it, or create with SEC_RESERVE and VirtualAlloc(MEM_COMMIT) the used extent on the view before writing (verify that other views see the committed pages).
- Close the shm fd right after mmap. Keep only the control-block fd if it carries the liveness lock.
- Optional: after a message larger than N pages, release those pages with MADV_REMOVE or FALLOC_FL_PUNCH_HOLE.

## [major] SharedStack storage is sized by the compile-time bound and zero-filled: each call allocates and clears ~80 MiB once the bound is 16 MiB (9 (MPCABI_MAX_STACK_BYTES 'bound only'), 8)
SCENARIO: SharedStack::Storage is std::array<unsigned char, MaxStackBytes>, value-initialized by make_unique (include/mpcabi/rpc/stack.hpp:483-486, 123), whatever the runtime capacity.

One call creates about five of them (remote.hpp:132; runtime.hpp:388, 400, 1043, 1048). Once MPCABI_MAX_STACK_BYTES becomes 16 MiB, every call allocates and zeroes about 80 MiB, even with StackBytes{64 KiB}. That costs roughly 10 ms or more per call including page faults.

This fails the §10 latency guard (2000 noop calls well under 2 s) at default settings. Nesting multiplies the cost: depth 64 × 2 × 16 MiB per thread.
AMENDMENT: - Size SharedStack storage to the negotiated stackBytes.
- Allocate it without value-initialization (aligned operator new, or new unsigned char[n]).
- Reuse it: cache one argument/result buffer pair per nesting level in the link (or per thread), so the steady-state call path allocates nothing.
- State explicitly that no buffer is ever sized by MPCABI_MAX_STACK_BYTES.

## [major] Library threads: self-join, finished threads never reaped, no server-wide cap, and a per-connection link cap below common pool sizes (3, 4, 9 (library threads))
SCENARIO: 1. Self-join. An async callback handler running on D_E calls remote.close() on disconnect. §4 says 'stop M and every D_E', so D_E joins itself. join throws resource_deadlock_would_occur inside noexcept close(), which means terminate. A server function that calls Server::requestStop() joins its own S_T the same way. close() can also deadlock: it blocks on D_E/S_T threads running user code that may need a lock the closing thread holds.

2. Finished threads are not reaped. Finished S_T/D_E threads are joined only by their owner. A client doing thread-per-request on a long-lived Remote leaves one finished, unjoined S_T per request, and each keeps its stack mappings. After about 30k requests vm.max_map_count (65530) is exhausted, and both thread creation and mmap fail.

3. No server-wide bound. The only bound on S_T is connections × 64. A client that leaks one Remote per request across 8 pool threads adds 8 server threads per leaked Remote.

4. Link cap. MPCABI_MAX_LINKS_PER_CONNECTION is 64 per direction. Pool threads never exit, so their thread_local destructors never run and their links stay open. With a 96-core OpenMP region, or a 128-thread pool sharing one Remote, the 65th thread's call fails. A server firing callbacks from a large pool fails permanently.

5. std::thread construction can throw (EAGAIN) in the accept thread or in M. The spec does not say what happens then.
AMENDMENT: - requestStop() and close() only publish Closed and wake; they never join.
- Joins happen in run() or in destructors, on threads the library did not create. If the caller is a library thread of the same core (detected with a thread_local marker), detach that thread instead. It holds a shared_ptr to the core state until it exits.
- Reap finished responder threads on every link creation and on each liveness tick.
- Add a Server option for the maximum total responder threads (default e.g. 1024). Beyond it, OpenLink fails with an RpcError naming the option.
- Catch std::system_error from thread creation and return it to the requester as RpcError.
- Make the per-connection link cap a runtime option with a high default, and document that a pairing lasts as long as the client thread.
- Offer idle-link reclamation only as an opt-in, because it breaks §10's 'stable server thread / thread_local state' guarantee.

## [major] §2 routing state, the last error and the stub tables are per-module header state, so they break with DLLs and shared objects (D7) (2, 3, 6 (D7))
SCENARIO: Routing state:
- The §2 dispatch stack and per-thread link table would be header-instantiated thread_locals, as Runtime::currentRuntime_ and threadStates_ are today (include/mpcabi/rpc/runtime.hpp:1472-1473).
- On Windows, and on Linux with -fvisibility=hidden or RTLD_LOCAL plugins, each module has its own copy.
- Example: D_E dispatches an async callback in module A. The user handler, compiled in module B, calls the same connection through a trampoline instantiated in B. B's dispatch stack is empty, so the call opens a second link, and a new server thread runs it while E is blocked waiting for the callback. If E holds a lock that call needs, it deadlocks, and §2's thread affinity is lost.

Last error:
- It is a function-local static thread_local in a header (include/mpcabi/detail/last_error.hpp:55).
- The stub sets module A's copy and the user reads module B's, so the 'fallback value + last error' contract of §3/§6 is invisible.

Stub tables (§6 'one table per module'):
- If CallbackStubs is built in a plugin and passed to a Server built in the host, materialize uses the host's table while the stubs read the plugin's.

Today every compiled part is a STATIC library (CMakeLists.txt:27, 52, 125), so even the compiled state is per module.
AMENDMENT: - Make this a hard requirement on the D7 package: per-thread state (dispatch stack, link table, last error) lives in one exported object of the mpcabi shared library, reached through an out-of-line accessor.
- When mpcabi is linked statically into more than one module, document that only one of them may use the RPC layer.
- Reach tables through objects, not header statics: each TypeRegistry callback entry stores the Table* captured where its stubs were instantiated, and materialize, release and stub calls all go through that pointer.

## [major] Compile-time limits in header code: modules built with different -D values are silently merged in one process (9 (D1 with D7))
SCENARIO: libmpcabi.so (or a plugin) is built with the defaults. The application is built with -DMPCABI_MAX_FUNCTION_COUNT=512, or a different MPCABI_MAX_OBJECT_NAME_BYTES.

On Linux with default visibility, the dynamic linker interposes inline functions and templates with vague linkage. Code compiled with one set of limits then runs on objects laid out with the other, writing out of bounds in FunctionCollection and TypeRegistry arrays.

The limits fingerprint only compares processes on the wire, never modules within one process.
AMENDMENT: - Wrap every limit-dependent declaration in an inline namespace whose name is token-pasted from the layout-relevant MPCABI_* values. Differently configured modules then get different mangled names, giving a link error or separate copies instead of a silent merge.
- The shared library exports mpcabi_config_fingerprint(). Header code checks it once on first use and fails with a clear message on mismatch.

## [major] Exit and DLL unload: process-wide tables destroyed while threads still run, TLS destructors under the loader lock, joins from DllMain (4, 6, 8 (exit and unload, D7))
SCENARIO: Linux:
- When main returns, static destructors run while S_T, E, D_E and the accept thread are still running.
- A stub table or trampoline pool created on first use as a function-local static is destroyed. A concurrent stub call then reads freed memory, and the process crashes at exit.

Windows:
- thread_local destructors run from TLS callbacks under the loader lock.
- Deadlock example: the registry destructor waits for a core mutex that M holds while M waits for a new D_E to attach. D_E cannot start until the loader lock is free (DLL_THREAD_ATTACH), so all three threads deadlock.
- At process exit, other threads are killed before DLL detach, and the mutexes they held are never released.
- A Server or Remote destroyed from a DLL's static destructors (FreeLibrary) joins library threads under the loader lock, so FreeLibrary hangs.
- thread_local destructors of an unloaded DLL never run for other threads, and TerminateThread skips them too. That client thread's link never closes, and its S_T waits forever, because liveness is per process.
AMENDMENT: - Process-wide tables are immortal: either allocated once and never freed, or constant-initialized with a trivially destructible type (static_assert it).
- The registry destructor only does atomic stores and wakes (publish Closed). No locks, no joins, no allocation, no last-error writes.
- Keep all per-thread state in one thread_local aggregate, so destruction order is defined.
- Never hold a mutex while waiting for a thread to start or attach.
- Document: destroy or stop the Server/Remote before unloading the module or returning from main, never from DllMain or DLL static destructors.
- Optional per-link peer-thread liveness:
  - Linux: a robust 'alive' mutex locked by the peer thread for the link's life (trylock returns EOWNERDEAD when that thread is gone);
  - Windows: a named mutex owned by the peer thread (WAIT_ABANDONED).

## [major] 'validate, copy out' reads shared memory twice; D9 needs snapshot-then-validate (1 (Receive), 5 (validation), D9)
SCENARIO: The receiver reads extents, counts and offsets from the mailbox header in shared memory to validate them, then reads them again for the memcpy. Even code that reads a field once in source can compile to two loads, because the fields are neither atomic nor volatile.

A peer that changes top, bottom or the pointer-copy count between the check and the copy causes an out-of-bounds write into the local private stack buffer. That is exactly the local corruption D9 forbids.

LinkHeader stride and stackBytes have the same problem if they are re-read after open.
AMENDMENT: - Copy the MessageHeader into a private struct with a single memcpy (or relaxed-atomic/volatile loads) before any check.
- Validate and NUL-terminate the private copy, and use only it (extents, offsets, counts, names) for the payload copy.
- Read LinkHeader layout fields once at open into local constants, and never re-read them.
- Add a test that flips extents while the peer is receiving.

## [major] Stub slots are reused after release, so a stale stub pointer delivers callbacks to a different client (6 (process-wide stub table, D6))
SCENARIO: D6 lets the server keep a stub pointer.

1. Client A disconnects, and its stub entries are freed.
2. Client B registers the same callback type and gets the same slot.
3. The server's stored pointer for A now invokes B's callback with data meant for A.

The entry generation cannot catch this, because the server only holds a code address.
AMENDMENT: - Reuse freed entries least-recently-freed first.
- Expose a connection-closed hook (the onDisconnect hook in the decisions list) that passes the list of released stub pointers, so servers can drop them.
- Document that a stub pointer is valid until its registration is released or its connection closes, and that afterwards it may alias a later registration.

## [major] OpenLink through the listener: 64 shared slots, slots leak on client death, polling, and a cross-process lock a stopped client can hold (3 (OpenLink through the listener))
SCENARIO: - Every new client thread's first call takes a listener slot.
- Slot leak: a client that dies between Accepted and releasing its slot leaves it Accepted forever, because nothing reclaims slots. After 64 such deaths, nobody can connect or open a link.
- Polling: when all slots are busy (one client starting a 100-thread pool), the 'existing control plane' falls back to allocateSlot's 1 ms sleep loop (listener.hpp:621). Initialization waits also poll (listener.hpp:562). Both violate D4.
- Held lock: a client stopped in a debugger (or SIGSTOPped) while holding the listener mutex blocks the accept thread. It also blocks Server::requestStop and ~Server, because Listener::requestStop takes the same mutex (listener.hpp:335). The robust attribute only covers death.
AMENDMENT: - Use the listener for connect only, and create links through the connection control block (see simplifications).
- Listener slots are claimed by CAS and carry the requester's liveness token.
- The accept thread reclaims a slot whose requester is dead, or that is older than the handshake timeout.
- When all slots are busy, connect fails immediately with an RpcError instead of sleeping.
- The RPC path then has no cross-process mutex at all.

## [minor] Futex mechanics are left unspecified (7 (SharedWaitWord on Linux))
SCENARIO: - FUTEX_WAIT takes a relative timeout, so wait(expected, deadline) drifts or overshoots when it is restarted after EINTR, EAGAIN or a spurious return.
- On 32-bit Linux built with a 64-bit time_t, SYS_futex reads a 32-bit timespec and gets garbage timeouts.
- An atomic that is not lock-free (for example atomic<uint64_t> on some 32-bit targets) silently uses a process-local lock when placed in shared memory.
- Non-Linux POSIX systems have no futex, yet the spec still talks about 'POSIX'.
AMENDMENT: - Use FUTEX_WAIT_BITSET with FUTEX_BITSET_MATCH_ANY and an absolute CLOCK_MONOTONIC deadline, looping on EINTR/EAGAIN.
- Use SYS_futex_time64 where time_t is 64-bit on a 32-bit ABI.
- static_assert is_always_lock_free and 4-byte alignment for every atomic placed in shared memory.
- Use wake(1) for messages and wake(INT_MAX) for Closed.
- #error on non-Linux POSIX until a backend exists.

## [minor] An odd StackBytes misaligns the second mailbox's state word (1, 5 (mailbox stride))
SCENARIO: checkedStackBytes accepts any size (include/mpcabi/rpc/detail/validation.hpp:17). With stride = 4 + header + 2×stackBytes, an odd StackBytes leaves the second state word only 2-byte aligned. FUTEX_WAIT then returns EINVAL on every wait. The misaligned atomics also become split locks (SIGBUS under split_lock_detect=fatal) or alignment faults on ARM64.

Separately, all the hot words share cache lines.
AMENDMENT: - Round stackBytes up to 64.
- Put each state word and the header on their own 64-byte line, with a stride that is a multiple of 64.
- The opener validates stride, alignment and total size from the published header (D9).

## [minor] The limits fingerprint is never reached when builds differ (5, 9 (limits fingerprint))
SCENARIO: The client computes object sizes from its own limits:
- Windows section names embed that size ('Local\<name>.<size>', src/os/windows/shared_memory.cpp:54-61);
- POSIX compares st_size (src/os/posix/shared_memory.cpp:132).

A client built with a different MPCABI_MAX_OBJECT_NAME_BYTES therefore gets 'OpenFileMappingA: not found', which reads as 'server not running', or 'size mismatch', before any fingerprint is read.
AMENDMENT: - Start the listener object with a fixed-size, limit-independent header {magic, protocol, abi marker, fingerprint, sizes}, and check it at connect.
- The server publishes the exact sizes of link and control-block objects.
- Drop the size from Windows names, and validate the size against the header instead.

## [minor] Opt-in priority inheritance breaks across PID namespaces and on kernels without PI (7 (MPCABI_POSIX_PRIORITY_INHERITANCE))
SCENARIO: PI futexes look up the owner TID in the waiter's PID namespace. Across containers, glibc's robust-PI lock path either fails its assertion (e != ESRCH || !robust) and aborts, or waits forever. WSL1 and some sandboxes reject PI entirely.
AMENDMENT: - When PI is enabled, exchange /proc/self/ns/pid inodes at connect and refuse a mismatch.
- Fall back to non-PI on ENOTSUP at init.
- Document both behaviours.

## [minor] Robust mutexes need a minimum glibc version and must never be re-initialized in place (7 (robust mutex))
SCENARIO: - glibc before 2.26 has robust-mutex lost-wakeup and deadlock bugs (BZ #20973, #21778).
- Re-initializing a robust mutex in place while another process holds it overwrites that owner's robust-list links, and the kernel walks garbage when that thread exits.
AMENDMENT: - State the minimum glibc version.
- Never call pthread_mutex_init on an object that has been published. A new instance gets a new object name.

## [minor] S_T and D_E run user code with whatever thread attributes they inherited (3, 4 (library threads))
SCENARIO: - The accept thread is created in the Server constructor, and S_T threads inherit its signal mask. A daemon that later blocks SIGTERM to handle it in a sigwait thread still gets SIGTERM delivered to S_T threads.
- User functions that need COM, a larger stack, a priority or a thread name have no hook to set them.
AMENDMENT: - Add thread start/exit hooks and a stack-size option for S_T, D_E and M.
- Create library threads with async signals blocked.
- Never block SIGSEGV, SIGBUS, SIGFPE or SIGILL: a forced fault signal that is blocked kills the process, and the heap's signal fault backend needs SIGSEGV/SIGBUS.

## [minor] Lazily created link mappings can occupy a fixed heap window (1, 9 (address space))
SCENARIO: Over the process lifetime, up to 128 link mappings per connection, each up to 4×16 MiB, are placed anywhere by mmap or MapViewOfFile. A ClientHeap opened after the first calls, or a proxy server's upstream ClientHeap, can find its fixed window already occupied.
AMENDMENT: Either document 'open heaps before connecting', or keep link mappings out of registered heap windows by reserving the windows early.

## [minor] fork() while connected corrupts the parent's links (4 (fork))
SCENARIO: - A forked child inherits the link mappings and the forking thread's registry. Its first call writes into the parent's link mid-conversation.
- With OFD liveness, the child's inherited fd also keeps the parent's liveness lock alive after the parent dies.
AMENDMENT: - Install a pthread_atfork child handler that marks every connection unusable in the child (calls throw TransportError) and closes the inherited control-block fds.
- Document fork without exec as unsupported while connections are open.

## [minor] On Linux a peer can crash the other process by truncating the shm object (D9, 5 (Linux))
SCENARIO: Any process that can open a named POSIX shm object can ftruncate it. The other side's next access beyond the new end of file raises SIGBUS, and that process crashes instead of seeing a broken link. Windows sections cannot shrink, so this affects Linux only.
AMENDMENT: Either document this as a Linux limitation of D9, or use memfd_create with F_SEAL_SHRINK for links, passed with SCM_RIGHTS or pidfd_getfd.

## [minor] Windows namespace, security attributes and name squatting are unspecified (5, 7 (Windows objects))
SCENARIO: - Every object is created in Local\ with NULL SECURITY_ATTRIBUTES.
- A server running as a service (session 0) cannot be reached from user sessions.
- Objects created by an elevated server carry that token's default DACL, so a non-elevated client cannot open them, and OpenProcess may be denied.
- Another process in the same session can pre-create a mailbox event name and steal auto-reset signals.
- The decided 'object permissions (Local/Global, POSIX mode)' item is missing from the spec, yet every new per-link event and mutex needs it.
AMENDMENT: - Add one ObjectAccess option (namespace Local/Global, a SECURITY_ATTRIBUTES/SDDL string, a POSIX mode) applied to every object creation, events included. Note that Global\ sections need SeCreateGlobalPrivilege.
- Creators fail on ERROR_ALREADY_EXISTS, and openers use the Open* APIs.
- Unpredictable nonce-based names (issue 5) make squatting harder.

## [simplify] 7, 3
CURRENT: SharedConditionVariable (a futex sequence on Linux, a generation-counted semaphore on Windows) and SharedEvent are rewritten only to serve the listener. With a single semaphore, 'a dying waiter leaves no state behind' and 'a broadcast wakes exactly the earlier waiters' cannot both hold, because a dead waiter's token is consumed by a later waiter. The WP1 brief already grows this into a 64-slot waiter registry with pid-based reclamation.
SIMPLER: Delete both primitives. Every cross-process wait becomes a SharedWaitWord with exactly one waiter: CAS-claimed listener slots, each with its own wait word, plus one request doorbell sequence for the accept thread. 'No free slot' fails fast.

## [simplify] 7
CURRENT: A robust SharedMutex with poisoning, used by both the shared heap and the listener.
SIMPLER: Keep no cross-process mutex in the RPC path (the listener becomes lock-free). SharedMutex then exists only for the heap, and its poisoning semantics matter in one place only.

## [simplify] 1, 5
CURRENT: Two mailboxes per link, each {state, header, region[2][stackBytes]}: about 4×stackBytes per link.
SIMPLER: Strict alternation means at most one message per link is ever in flight. Use one message header and one payload area (args/copy-back + return, 2×stackBytes) plus two 32-bit wait words, one per direction. Memory and commit are halved and the protocol is unchanged.

## [simplify] 4
CURRENT: Every wait site times out each MPCABI_LIVENESS_PERIOD_MS and checks the closed flags and the peer pid. With 1000 idle links, that is 1000 wakeups per second on each side.
SIMPLER: Windows: wait on {mailbox event, peer process handle} with WaitForMultipleObjects, so no timeouts are needed at all.

Linux: one owner per connection (the server accept thread, the client's M) probes the liveness lock on its tick and publishes Closed on every link of a dead peer. Idle responders (S_T, D_E) wait untimed. Only initiators waiting for a reply keep a timed probe.

## [simplify] 7
CURRENT: Each sync word has its own 'initialized' CAS state machine with an unbounded yield spin (include/mpcabi/thread/detail/shared_sync_initialization.hpp:57-83). It spins forever if the initializer dies, and it uses placement-new over live shared memory.
SIMPLER: Creators fully initialize an object before publishing its name. Openers validate magic, version and fingerprint once. Delete the per-word state.

## [simplify] 1, 5
CURRENT: A per-link frame counter in shared memory, with frameId and replyTo in every message.
SIMPLER: Frames are strictly LIFO per link, so a reply always answers the innermost outstanding request. Validate replies against a locally kept depth instead of a counter the peer can write.

## [simplify] 3
CURRENT: Two link-creation mechanisms: call links go through the listener and the accept thread, callback links go through the control block and M.
SIMPLER: Use one path for both directions:
- the initiator creates the link, writes a doorbell entry {name} into the connection control block, and waits on the link's own attach word;
- the peer's connection thread (accept/doorbell thread, or M) starts the responder, which attaches.

The listener only handles connect.

## [simplify] 7
CURRENT: Kernel-object names are stored in shared words (SharedPriorityMutexWord::name, semaphoreName) and read back by openers.
SIMPLER: Derive names locally from (endpoint, nonce, connection id, link index, role, type). This removes truncation, peer-chosen names and D9 string checks.

## [simplify] 4
CURRENT: 'On timeout it removes the link', plus ad hoc cleanup of leftovers after crashes.
SIMPLER: On Linux, unlink every link and control block right after attach, so only objects that were never attached can leak. Those carry the instance nonce and are swept at listener takeover.

