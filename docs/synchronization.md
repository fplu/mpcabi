# Synchronization and shutdown model

This document is normative for changes to the listener, session transport, RPC runtime, and process-shared synchronization primitives. The implementation may change, but the ownership, state-transition, wake-up, and lock-order invariants below must remain true.

## Actors and shared state

```text
CLIENT PROCESS                                      SERVER PROCESS

application threads                                application/control thread
       |                                                       |
       v                                                       | requestStop()
   Rpc::Remote                                                  v
       |                                               Server accept thread
       |                                                       |
       +------------- ListenerState shared memory -------------+
       |              mutex + request/accept signals            |
       |                                                       v
       |                                             ServerSessionThread
       |                                                       |
       +---- clientToServer WireQueue ------------------------->|
       |       queue mutex + notEmpty + notFull                 |
       |                                                       |
       |<--- serverToClient WireQueue --------------------------+
               queue mutex + notEmpty + notFull

Channel terminal state, stored in ChannelState:
    clientClosed  -- written once from 0 to 1 by the client side
    serverClosed  -- written once from 0 to 1 by the server side
```

A listener is a rendezvous/control plane. Every accepted client receives a dedicated `SharedChannel`; established sessions do not share the listener queues.

## Lock inventory and ordering

| Lock | Protects | May block while held? |
|---|---|---|
| `ListenerState::mutex` | listener slots and request/accept state | only on listener conditions |
| `WireQueue::mutex` | one queue's head/tail/count/messages | only on that queue's conditions |
| `Server::sessionsMutex_` | session table/reference leases | **never** during thread join/destruction |
| `Runtime::pendingMutex_` | pending-message buffer | no transport waits |
| `Runtime::callbacksMutex_` | callback registry/leases | no transport waits |
| `Runtime::parentMutex_` | active frame-parent records | no transport waits |
| shared heap control lock | allocator metadata | no RPC waits |

There is no supported nested order between listener, queue, server-session, runtime, and heap locks. Code must release one subsystem lock before entering another potentially blocking subsystem. In particular, worker destruction and `std::thread::join()` must occur after `sessionsMutex_` is released.

## Listener slot state machine

```text
                     server accept
        +-----------------------------------+
        |                                   v
     [Free] -- client request --> [Requested] --> [Creating]
       ^                              |              |   |
       |                              |              |   +-- create failed --> [Closed]
       |                              |              |
       |                              |              +-- publish succeeds --> [Accepted]
       |                              |              |
       |                              +-- stop ------+-- stop/cancel -------> [Closed]
       |                                                                  |
       +---------------------- client releases terminal slot <------------+
```

Critical invariant: `Creating -> Accepted` is conditional. `Listener::tryCompleteAccept()` returns false if client cancellation or listener shutdown changed the slot first. A server worker that cannot publish `Accepted` is unadvertised and must be removed, stopped, and joined. It must never remain in the server session table.

## Session queue algorithm

Each direction is a bounded ring queue. Producers wait on `notFull`; consumers wait on `notEmpty`.

### Send

1. Lock the outbound queue mutex.
2. While the queue is full and neither endpoint is closed, wait on `notFull`.
3. If either endpoint is closed, fail with `TransportError`.
4. Enqueue exactly one message.
5. Notify `notEmpty`.
6. Unlock.

### Receive

1. Lock the inbound queue mutex.
2. While the queue is empty and neither endpoint is closed, wait on `notEmpty`.
3. If data is queued, dequeue it even if the peer has already published closure. This permits final RPC returns to drain after shutdown.
4. If the queue is empty and closure is published, fail with `TransportError`.
5. Notify `notFull` after dequeue.
6. Unlock.

### Close

Closing is monotonic. The local side stores its close flag with release ordering and notifies both `notEmpty` and `notFull` conditions in both directions. Therefore:

- a receiver blocked on an empty queue wakes when the peer disappears cleanly;
- a producer blocked on a full queue wakes when the peer disappears;
- messages enqueued before closure are still drainable;
- an RPC waiter that observes an empty queue plus peer closure reports a transport error instead of polling forever.

## RPC frames and nested dispatch

Outgoing request frames record their parent while active. Incoming parent records are retained only for request kinds (`FunctionCall` and `CallbackCall`), because only requests participate in nested-dispatch ancestry checks. Return/failure frames must not be inserted into the parent table: they are terminal responses and would otherwise accumulate for the lifetime of a runtime.

During `waitForReturn(frame)` the runtime may dispatch only request messages that satisfy the documented conversation/thread ancestry checks. Unrelated messages are parked in the bounded pending buffer. A matching `Return`/`Failure` ends the wait. Peer closure with no queued response raises `TransportError`.

## Graceful shutdown sequence

```text
application shutdown RPC
        |
        v
server user function sets application stop flag
        |
        v
function returns
        |
        v
runtime serializes + enqueues final Return
        |
        v
server control thread stops listener / session runtime
        |
        v
client drains queued Return
        |
        v
client Runtime teardown publishes clientClosed
        |
        v
server worker exits; server publishes serverClosed on channel destruction
```

`Runtime::requestStop()` requests dispatch-loop termination but does not destroy the channel while a worker may still be serializing a response. `ServerSessionThread` joins the worker before its `Runtime` is destroyed. Since receive drains already-queued data after closure, the final return cannot be lost merely because teardown follows immediately afterward.

Server session-table operations move workers out while holding `sessionsMutex_`, then release the mutex before destruction/join. This prevents a session shutdown path from blocking all session bookkeeping.

## Shared synchronization object initialization

Process-shared mutex and condition-variable words use:

```text
Uninitialized -- CAS by one actor --> Initializing -- success --> Initialized
       ^                                  |
       |                                  +-- construction failure --+
       +-------------------------------------------------------------+
```

A contender that sees `Initializing` waits/retries. If the initializer rolls back to `Uninitialized`, the contender must retry the ownership CAS; it must not treat rollback as successful initialization. Only observing `Initialized` permits opening the native synchronization object without taking initialization ownership.

## Shared heap synchronization

Allocator metadata is protected by the heap control lock. Invalid free operations are defensive no-ops: null, non-block payload addresses, and already-free blocks must not be reinserted into the free lists. Invariant traversal is bounded by segment capacity rather than an arbitrary fixed block count.

## Callback pointer resolution

`CallbackCall::resolveBuffer()` intentionally returns an attached remote copy when one exists and otherwise falls back to the raw pointer value. The fallback is valid only for memory known to be address-valid in the callback process, such as the fixed-address shared heap or same-process callbacks. It is **not** validation of an arbitrary peer-supplied pointer. Use `copyBufferFromRemote()` / `tryCopyBufferFromRemote()` when the contract requires an attached copy.

## Review checklist

Any synchronization change must answer all of these questions:

1. Which actor owns every state transition, and can another actor win the transition first?
2. What exact predicate is checked around each condition-variable wait?
3. Which state change wakes a blocked producer and a blocked consumer?
4. Can peer closure leave a waiter asleep forever?
5. Can a final queued response still be consumed after peer closure?
6. Is any thread join, process wait, RPC call, callback, heap operation, or other unbounded operation executed while a bookkeeping mutex is held?
7. Can initialization rollback be mistaken for successful initialization?
8. Are all terminal/closed states monotonic and idempotent?
9. Can an unadvertised session worker survive a failed listener publication?
10. Does every regression test have a bounded external test timeout so a synchronization bug fails CI rather than hanging it?

## Native thread-stack budget

Nested RPC and callbacks are deliberately re-entrant: while a thread waits for a response it may dispatch a descendant request on the same native thread. Therefore per-frame payload storage must not scale the native C++ call stack by `MaxStackBytes`. `SharedStack` keeps its bounded payload in aligned heap storage while the small allocation metadata remains in the object itself. Copies are deep copies so two `SharedStack` values never alias payload bytes.

This is a synchronization/liveness requirement as well as a memory-layout choice. Windows worker threads commonly have approximately 1 MiB of native stack; embedding a 64 KiB payload in every nested frame can turn otherwise-correct re-entrant dispatch into a stack-overflow access violation. CI includes a Linux constrained-stack run (`ulimit -s 1024`) of the RPC test target to detect regressions in native stack consumption.
