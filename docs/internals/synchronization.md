# Synchronization

The transport's code lives in `src/rpc/` and `include/mpcabi/rpc/detail/`, and its shared layouts in
`shared_layout.hpp`.

## Actors

| Actor | Side | Thread | Sleeps on |
|---|---|---|---|
| T | client | an application thread that connects or calls | its listener slot word, the link-setup relay, its incoming mailbox |
| M | client | `mpcabi-m`, one per `Client` | `clientDoorbell` and the server's liveness token |
| D_E | client | `mpcabi-cb`, one per callback link | mailbox 0 of its callback link |
| A | server | `mpcabi-acc`, the accept thread | the listener doorbell, with a timeout while a slot is held |
| N | server | `mpcabi-n`, one per connection | `serverDoorbell` and the client's liveness token |
| S_T | server | `mpcabi-s`, one per call link | mailbox 0 of its call link |
| E | server | any thread that calls a client back | the link-setup relay, its incoming mailbox |

Every shared word that a thread sleeps on is a `thread::SharedWaitWord` in `WakeMode::SingleSleeper`: a futex on Linux,
and on Windows one auto-reset event per word, set only when a sleeper is counted, which refuses a second sleeper. A wait
or wake that fails breaks the handle, and the transport then gives the object up: a link closes, a watcher closes its
connection, or the accept thread stops the server.

| Word | Sleeper | Changed by |
|---|---|---|
| Listener doorbell | A | T claims, requests and cancels; `requestStop()`; N when it finished |
| Listener slot word | its claimant T | A answers or reclaims; a takeover revokes |
| `serverDoorbell` | N | T attaches, requests call links, posts releases; D_E and M answer; S_T ends; `requestStop()`; the client's close sets bit 0 |
| `clientDoorbell` | M | E requests callback links; N answers; D_E ends; `close()` stops M; N's close sets bit 0 |
| `releaseSpace` | a client thread that posts a release | N after it consumed releases; `close()` and the server's death |
| Mailbox state | the receiving end | the sender sets FULL, any close sets CLOSED, N sets STOPPING on call links |

## State machines

Listener slot, one word of `(sequence << 8) | state` per slot, 64 slots. The sequence advances on a claim and on a
reclaim:

<!-- diagram -->
```text
Free --T: claim--> Claimed --T: request--> Requested --A--> Creating --A--> Accepted --T--> Free
                      |                          |                |
                      |                          +--T: cancel-----+------> Cancelled --T--> Free
                      |                                           +--A---> Rejected ---T--> Free
                      +--T: give back--> Free
any state but Free --A: claimant token free--> Revoked --A--> Free
```

T takes its claimant token before it claims, and A probes the tokens of held slots once per
`ServerOptions::livenessPeriod`. An acceptance that T sees after its deadline still counts. A server that takes the
listener over frees the slots of dead claimants and revokes those of live ones.

Control block attach state: `Pending` to `Attached` by T, which then rings `serverDoorbell`; `Pending` to `Abandoned` by
T when its connect fails, or by N at the handshake deadline, a stop or a close.

Link request slot, one array per direction, `maxLinksPerConnection` slots each; the sequence advances on `Free` to
`Reserved`:

<!-- diagram -->
```text
Free --initiator--> Reserved --initiator--> Requested --responder watcher--> Claimed --responder side--> Done | Rejected
Requested, Claimed --initiator at its deadline, or its side's close--> Abandoned
Done --responder side reaped the link's thread--> Free;  Rejected --initiator--> Free;  Abandoned --responder--> Free
```

A client thread's call link: T posts the request and rings `serverDoorbell`; N creates the link and its S_T, answers
`Done` and rings `clientDoorbell`. A callback link: E creates the link, posts the request and rings `clientDoorbell`; M
starts D_E, which opens the link, answers `Done` and rings `serverDoorbell`. The thread that did not create the link
moves its state from `Pending` to `Attached`; the creating side moves a link that nobody attached in time to
`Abandoned`, which closes both mailboxes.

Mailbox state word, one per direction of a link: FULL 1, CLOSED 2, STOPPING 4.

- Send: write the header and the used extents, compare-exchange to add FULL while neither FULL nor CLOSED is set, wake.
  FULL already set, or an unknown bit, is a protocol violation, which closes the link.
- Receive: FULL wins over CLOSED and STOPPING, so a reply already sent is delivered after a close. The receiver copies
  the header out, checks the copy, copies the payload with the checked values, then clears FULL.
- CLOSED with an empty mailbox fails the wait with `TransportError` (`Closed`). STOPPING with an empty mailbox ends an
  idle server thread.
- A call with a timeout sleeps until its deadline. Past it, an empty mailbox or a nested request makes the caller close
  the link, then its `Client` as `close()` does, and fail with `Timeout`; a later reply is dropped.

A thread that waits for a reply at depth d runs a request at depth d + 1 on itself and returns on its reply at depth d;
anything else breaks the link.

## Eventcount wakes and close bits

The doorbells and `releaseSpace` are eventcounts. A waker publishes its entry with a release store, then adds to the
word and wakes; a sleeper loads the word, scans the entries, and sleeps only while the word still holds what it loaded.
A doorbell ring adds 2 and keeps bit 0 for the close of the connection, and a mailbox keeps CLOSED in its state word:
each close changes the word that its waiter sleeps on, so no waiter misses it.

The outcome of a link request has no word of its own. The responder side writes it into the slot and rings the initiator
side's doorbell; that side's watcher then bumps a relay generation under the connection's mutex and notifies the
condition that initiators wait on, until their handshake deadline. A watcher that called would wait for its own relay,
so watchers refuse calls.

The transport polls in four places only: connect while the listener does not exist (backoff of 1 to 64 ms up to the
handshake deadline), a server start while the listener object exists but is not ready (the same backoff for up to 1000
ms), the accept thread while a slot is held, and the Linux watchers, which probe the peer's lock once per
`livenessPeriod`.

## Close, stop, reap and fork

`Client::close()`, in order:

1. Under the connection's mutex, mark the connection closing and take its link table; a second closer waits, unless it
   runs on M or a D_E.
2. Abandon the call-link requests still `Requested` or `Claimed`, and bump the relay.
3. Set bit 0 of `serverDoorbell`, which makes N close its side.
4. Stop M and join it; M rejects the callback-link requests left (`Closing`) and stops relaying.
5. Set CLOSED on both mailboxes of every link and wake them.
6. Wake a release poster, then join every D_E but the caller.
7. Mark the connection closed; the `Client` then frees its trampolines.

`Server::requestStop()` sets the stopping flag and rings the listener doorbell and every `serverDoorbell`. A rejects the
requested connects (`Stopping`). Each N sets STOPPING on mailbox 0 of its call links once and rejects new link requests.
A server thread that finds a request with STOPPING answers it with a failure, and an idle one ends; requests nested in a
running call are still served. Once its server threads ended, N closes the connection: it closes the links, rejects or
abandons the open requests, sets bit 0 of `clientDoorbell`, joins its server threads, waits for running dispatches, runs
`onDisconnect`, then rings the listener doorbell. A joins each finished N, and with no connection left it tears the
listener down, which lets `run()` return.

Reaping: a finished S_T rings `serverDoorbell`, and N joins it, frees its request slot and drops its link. A finished
D_E rings `clientDoorbell`, and M joins it, frees its slot and rings `serverDoorbell` so that N drops the closed link. A
finished N rings the listener doorbell, and A joins it.

Peer death: on Windows, a watcher waits on its doorbell's event and the peer's mutex together, without a timeout, and an
abandoned mutex means death. On Linux, it sleeps on the doorbell for at most `livenessPeriod`, then probes the peer's
lock, and a pidfd when both share a pid namespace. M then breaks the connection (CLOSED on every link, requests
rejected, poster woken), and N closes it as above.

fork: a `pthread_atfork` child handler advances the fork generation and closes the child's copies of the liveness tokens
without unlocking them. Every object compares generations: in the child, calls fail with `Closed`, `close()`,
`requestStop()` and `~Server` do nothing, the thread-exit hook leaks the inherited state, and a library thread whose
start hook forked skips its body.

## Teardown rules

- The destructors of the client core, the connections, the links, the server core and the shared server state never join
  or wait, and a library thread that nobody joined is detached. Their last reference can drop on M, D_E, A, N, S_T, or a
  caller of a function pointer or a stub, so a destructor never assumes its thread.
- Joins happen in `close()` (M, D_E), `run()` and `~Server` (A), N (S_T), A (N) and M (D_E), each with no mutex held. A
  D_E that closes its own `Client` detaches itself, and `~Server` on a server thread detaches A, which keeps the core
  until it returns.
- The thread-exit hook never joins, locks, waits, allocates or writes the last error: it closes the thread's links,
  which needs none of these. On Windows it runs under the loader lock, as does the end of every thread, so `join()`
  waits for an event that the thread sets after `ThreadOptions::onExit`; a `thread_local` destructor can then join.
- Handlers, hooks, server functions and thread hooks are user code, which runs with no library lock held; handlers are
  destroyed outside the locks.
- Trampoline pools, stub tables and the stub registry are allocated once and never freed, because a function pointer or
  a stub may be called after every `Client` and `Server` is gone. Process state is constant-initialized and trivially
  destructible, so it outlives static destructors.

## Lock inventory

| Lock | Protects | Held while |
|---|---|---|
| `Connection::mutex_`, `changed_` | state, relay generation, link table; the server's abandoned flag; the client's callback-thread records | waking words, waiting on `changed_` |
| `ClientConnection::postMutex_` | the release ring's tail | waiting for `releaseSpace`; it takes `Connection::mutex_` |
| `ServerCore::mutex_`, `changed_` | connections, join state, accept end, failure | ringing doorbells, waiting on `changed_`; it takes `Connection::mutex_` for `stats()` |
| `ClientCore::mutex_`, `callEnded_` | closing flag, function names, trampoline count, callback types and registrations | waiting on `callEnded_` in an unregistration; it takes `TrampolinePool::mutex_` |
| `TrampolinePool::mutex_` | the trampolines of a signature and their free list | nothing else |
| `StubRegistry::mutex` | the callback types bound in the process | binding a `Server`'s stub sets; it takes `StubTable::mutex_` |
| `StubTable::mutex_` | the stubs of one type and their free list | nothing else |
| `ConnectionCallbacks::mutex_` | the stubs that one connection holds and released | nothing else |
| POSIX fork registry mutex | the registered liveness tokens | their system calls, and a fork |
| Heap lock, process-shared | allocator metadata, growth | mapping and checking segments; it takes segment claims |

The order is: `ServerCore` before a connection, the post mutex before its connection, the client core before a pool, the
registry before a table, never two connections. No mutex is held across a join, a thread start, user code, or a wait on
a shared word, except the poster's wait for `releaseSpace`, which `close()` and the server's death end.
`thread::LocalMutex` is recursive on Windows and not on POSIX, so never take one twice.

## Review checklist

1. Which actor makes each transition, and what happens when another actor's compare-exchange wins first?
2. Does every change that a waiter waits for change its word and wake it, and does the waiter check its condition after
   loading the word?
3. Can a close, a stop or a peer's death leave a thread asleep?
4. Does a reply already in a mailbox still reach its caller after a close?
5. Is a join, a thread start, user code or a shared wait done under a mutex, or a lock taken out of order?
6. Can the last reference of an object drop on a thread that its destructor would wait for?
7. Is a value from shared memory read twice, or used before its copy was checked?
8. Do terminal states stay terminal, and can close and stop run twice and on any thread?
9. Does the change hold in a fork child and under the Windows loader lock?
10. Does a test reproduce each race, within its CTest timeout ([testing](testing.md))?
11. Does a nested call keep the native stack small? A call's stacks hold their data on the heap, and CI runs
    `mpcabi_rpc_tests` again with a 1 MiB native stack (`ulimit -s 1024`).
