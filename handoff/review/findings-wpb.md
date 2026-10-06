## [confirmed] [critical] Materialized callbacks are routed to the registering thread; using one from a call on any other client thread deadlocks the session
include/mpcabi/rpc/runtime.hpp:331 (scope rpc-runtime)

`invokeRemoteCallback` addresses every CallbackCall to `binding.ownerThreadId` (line 331). The conversation id comes from the frame currently being served (line 326).

The typed path (`exportCallback` → `findRegisteredCallbackDescriptor`) can only serialize callbacks that were materialized through `__mpcabi_materialize_callback`. For those, the binding is created once in `dispatchInternalFunction` (lines 1143-1147). Its owner is `activeRequestSourceThreadId`, which is the logical id of the client thread that sent the materialize request. `importCallback` then reuses that binding on every later call (`findSlotForObject`, line 286) without updating the owner. The binding's stored `conversationId` and `ownerFrameId` are never read anywhere.

On the client, `canDispatchWhileWaiting` (lines 467-471) refuses a CallbackCall whose destination is not the current thread. So the only thread waiting in that conversation parks the message. The registering thread can never dispatch it either, because it fails the conversation check (line 472).

Logical ids are unique per thread (`src/thread/context.cpp`). The bug therefore triggers whenever a callback registered on one thread is passed in a call made from another thread. The docs never say materialized callbacks are tied to a thread; `docs/callbacks.md` says the stub count is 'not per-thread'. The `AllowsConcurrentCallsFromOneRemote` test shows a `Remote` is meant to be shared across threads.

Failure scenario: Take `tests/test_rpc.cpp` `InvokesMaterializedCallback`. Keep `remote.registerCallbackWithGuard<Callback>(...)` on the test thread, but make the `callRemote(10, callback.get())` call from a `std::thread`.

The server stub sends a CallbackCall with destination = the test thread's id and the worker's conversation. The worker's `waitForReturn` parks it (line 998). The test thread is not waiting, so nothing ever dispatches it.

The worker blocks forever. The server session thread also blocks forever in `waitForReturn`. Because the session is single-threaded, every later call on that `Remote` from any thread hangs too. The `vector_math` remote facade registers its callbacks in `initialize()`, so any multithreaded user of `visit_ranges_until` or `find_first` deadlocks the same way.

Suggested fix: Route a CallbackCall to the thread that sent the request being served on the invoking thread (`threadState().activeRequestSourceThreadId`), not to the thread that materialized the binding. Alternatively, drop the destination check for CallbackCall: the conversation and ancestry checks already identify the single waiter that may run it. Add a test that registers a callback on one thread and uses it from another.

Verifier: confirmed (high): I traced the reported scenario (register on the main thread M, call `callRemote(10, cb)` from worker W) end to end. Nothing on the path stops the hang.

1. **Registration on M.** `Remote::registerCallback` (include/mpcabi/rpc/remote.hpp:329-338) calls `exportCallbackHandler` and then `materializeRemoteCallback` (runtime.hpp:245-254). That sends `__mpcabi_materialize_callback` through `callFunction`, with sourceThreadId = M (runtime.hpp:360). On the server, `dispatchRequestBody` sets `RequestSourceThreadScope(M)` (runtime.hpp:1047). `dispatchInternalFunction` then binds the slot with ownerThreadId = M (runtime.hpp:1143-1147). This binding is not a frame lease, so it outlives the frame. The client keeps the pointer-to-descriptor mapping in shared, non-per-thread tables (`materializedCallbackExports_` / `callbackFunctionPairs_`, runtime.hpp:741-791, guarded by `callbacksMutex_`).

2. **Call from W.** `writeArgument` for a function pointer goes to `writeCallback`, then `exportCallback`, then `findRegisteredCallbackDescriptor` (traits.hpp:474-477, runtime.hpp:170-183, 1532-1540). It returns the original descriptor. W's frameDepth is 0, so `callFunction` allocates a new conversation C2 (runtime.hpp:349-350).

3. **Server reuses M's binding.** On the server, `importCallback` finds the existing binding through `findSlotForObject` (runtime.hpp:286; callback.hpp:505-517) and does not update its owner. Type ids are name-based (traits.hpp:103-117), so the lookup matches. `invokeRemoteCal

Verifier: confirmed (high): I traced the reported scenario through the code and it holds. Nothing in the code, the C++ rules or the docs prevents it.

1. **The binding owner is fixed at registration time.**
   - `Remote::registerCallback` sends `__mpcabi_materialize_callback` from the registering thread T (include/mpcabi/rpc/remote.hpp:329-339, runtime.hpp:245-254).
   - On the server, `dispatchRequestBody` installs `RequestSourceThreadScope` with the request's `sourceThreadId`, which is T's id (runtime.hpp:1047).
   - `dispatchInternalFunction` then binds the slot with `ownerThreadId = activeRequestSourceThreadId` (runtime.hpp:1143-1147).

2. **Later calls reuse that binding without changing the owner.**
   - On worker thread W, `writeCallback` → `exportCallback` → `findRegisteredCallbackDescriptor` returns the original descriptor. Nothing in that path depends on the calling thread (runtime.hpp:170-183, 771-791).
   - The server's `importCallback` finds the existing binding through `findSlotForObject` (runtime.hpp:286). It only creates a new binding with the current request's source thread when none exists (288-293).
   - The binding's `conversationId` and `ownerFrameId` are written (callback.hpp:482-483) but never read anywhere (grep).

3. **The callback request goes to the wrong thread.**
   - `invokeRemoteCallback` takes the conversation from W's frame (runtime.hpp:326) but sets `destinationThreadId = binding.ownerThreadId`, which is T (runtime.hpp:331).

4. **W can never run it.**
   - `canDispatch

## [confirmed] [high] Full pending buffer drops an already-dequeued message: its owner hangs forever and orphaned replies fill the buffer for good
include/mpcabi/rpc/runtime.hpp:1237 (scope rpc-runtime)

`waitForReturn` takes a message off the shared queue (line 977) and only then tries to park it. If 16 messages (`MaxPendingMessageCount`) are already parked, `parkPending` throws `TransportError` (line 1237). The dequeued message is destroyed with the local buffer: it never reaches its owner, and nothing tells the peer.

The throwing thread also abandons its own outstanding frame, so the eventual response to that frame has no waiter:
- On the client, it stays parked forever, because no code ever evicts pending entries. Each such orphan permanently uses one of the 16 slots.
- On the server, `runServer` takes the stray Return from pending and passes it to `dispatchRequest` as if it were a request. `copyMessageToStack` rejects the Return's zeroed argument extents, so the server replies with a Failure. The client then parks that Failure forever.

The wait loop drains the queue without sleeping as long as messages for other threads or later conversations keep arriving. So a burst of more than 16 such messages is enough to trigger this. No doc or `limits.hpp` comment says that exceeding the limit loses messages; `docs/synchronization.md` only says unrelated messages 'are parked in the bounded pending buffer'.

Failure scenario: The server uses the default queue capacity (16). It binds `slow(cb)`, which calls `cb` (the client's handler sleeps 100 ms), and `addOne`.

1. Client thread 0 calls `slow(cb)`.
2. While the server session thread waits for `cb`'s return, 17 other client threads call `addOne`. Their requests are new conversations, so the session thread's `waitForReturn` parks 16 of them.
3. The 17th hits `parkPending` and throws. That `addOne` request is destroyed, and its client thread waits forever.
4. The `CallbackStub` catches the exception and returns 0, so thread 0 silently gets a wrong result from `slow()`.
5. Thread 0's late callback Return reaches `runServer`, which answers it with a Failure that the client parks forever.

The client side fails the same way with 18 or more threads making fast calls. One thread drains other threads' Returns into pending while their owners are asleep in `sleep_for(1ms)`, which can last about 15 ms on Windows.

Suggested fix: Never dequeue a message you cannot store. Check for free pending capacity before `tryReceive` (if full, poll pending and sleep), or make the pending store growable. Handle orphans deliberately: remember frames whose wait was abandoned and discard their responses, and make `runServer` discard Return/Failure messages instead of answering them as requests. Document the per-`Remote` concurrency limit.

Verifier: confirmed (high): I traced the server-side scenario from the public API and it holds. I found no guard, invariant or documented limit that prevents it.

1. **The message is taken before capacity is checked.** In `waitForReturn` (`include/mpcabi/rpc/runtime.hpp:959-1000`), line 977 calls `tryReceiveForWait`, which runs `SharedChannel::tryReceive` (`channel.hpp:151-171`). That pops the message from the shared ring and calls `notFull.notifyOne()`. Only afterwards does line 998 call `parkPending`. When `pendingCount_ >= MaxPendingMessageCount` (16, `limits.hpp:59`), `parkPending` throws `TransportError` at lines 1235-1237. The dequeued message exists only in the local `message` buffer (line 962), so it is lost. Nothing checks for free pending space before `tryReceive`.

2. **The shared queue gives no backpressure here.** The wait loop keeps draining the ring, so blocked senders keep waking up. The queue capacity therefore does not limit how many messages end up parked.

3. **Unrelated requests are always parked.** A new top-level call gets a fresh conversation id (`callFunction`, lines 349-350). `canDispatchWhileWaiting` (lines 472-475) returns false when the conversation differs, so `classifyForWait` returns Park.

4. **The server parks while it waits for a callback.**
   - Each `Remote` has a single server session thread (`remote.hpp:614-683`).
   - A server function that calls its callback goes through `CallbackStub::call`, then `invokeRemoteCallback` (lines 314-342), then `waitForReturn` on th

Verifier: confirmed (high): I traced the code and could not refute the finding. Nothing in the language, the OS, or the design docs makes this behaviour guaranteed or documented.

1. **The message leaves the queue before capacity is checked.**
   - `include/mpcabi/rpc/runtime.hpp:977` calls `tryReceiveForWait`, which calls `SharedChannel::tryReceive`. That function pops the message for good (`include/mpcabi/rpc/channel.hpp:151-171`, `popLocked` at :163/:415-420).
   - The message then lives only in the local buffer `message` (`runtime.hpp:962`).
   - `runtime.hpp:987-998` classifies it as Park and calls `parkPending`. At `runtime.hpp:1232-1241`, `parkPending` throws `TransportError` when `pendingCount_ >= MaxPendingMessageCount` (16, `limits.hpp:59`), before it stores anything.
   - During unwinding the buffer is destroyed, so the message is lost. Nothing reports the loss to its owner or to the peer.

2. **The server-side trigger is reachable without any timing luck.**
   - There is one `ServerSessionThread` per `Remote` (`include/mpcabi/rpc/remote.hpp:614-683`).
   - A server function that calls a callback sits in `invokeRemoteCallback`, then `waitForReturn` (`runtime.hpp:340`).
   - A top-level call from another client thread gets a new conversation (`runtime.hpp:349-350`). `canDispatchWhileWaiting` rejects it on the conversation mismatch (`runtime.hpp:472`), so it is always parked.
   - Pending is drained only by `runServer` (`runtime.hpp:1244-1256`). The wait loop drains the queue without sleeping (

## [confirmed] [high] `sendResponse` is noexcept but `SharedChannel::send` throws once the peer has closed: a client that disconnects mid-call terminates the server process
include/mpcabi/rpc/runtime.hpp:1093 (scope rpc-runtime)

`sendResponse` is declared `noexcept` (line 1093), but `SharedChannel::send` throws `TransportError` whenever either side has published closure. It throws immediately, or after a producer blocked on a full queue is woken by the close (`channel.hpp` lines 90-97). On Windows, the `SharedPriorityMutexRef` and `SharedConditionVariableRef` constructors can also throw `SharedSyncError`.

Any exception leaving a `noexcept` function calls `std::terminate`. Every request on both sides is answered through this function (`dispatchRequest`, line 1022). So a peer that closes while one of its requests is being served aborts the serving process. On the server, that kills every session of every client.

This also defeats the deliberate `TransportError`/`peerClosed` handling in `runServer` (lines 426-433), which is meant to end just that session cleanly.

Failure scenario: Deterministic repro, in the style of `tests/test_rpc.cpp` `RejectsMalformedCallbackPointerCopyCount`:
1. Connect a raw `SharedChannel` as Client.
2. Send a FunctionCall for a bound function that sleeps 100 ms.
3. Destroy the client `SharedChannel`, which sets `clientClosed`.
4. When the function returns, `dispatchRequest` → `sendResponse` → `send()` throws 'cannot send on a closed shared channel', and `std::terminate` aborts the server process.

Real-world triggers:
- A client closes or destroys its `Remote`, or exits with a static `Remote`, while another thread's call is in flight.
- A client disconnects while the server is calling one of its callbacks. The server's `waitForReturn` throws, the stub returns the fallback value, the user function returns, and `sendResponse` terminates.

Suggested fix: Remove `noexcept` from `sendResponse`. Either catch `TransportError` there and drop the response when the peer is closed, or let it propagate to `runServer`, which already ends the session on peer closure. In nested dispatch, drop the response and unwind instead of terminating.

Verifier: confirmed (high): Code path (server side), with no guard anywhere on it:
1. include/mpcabi/rpc/runtime.hpp:1093-1096 is `void sendResponse(const WireMessage& response) noexcept { channel_.send(side_, response); }`. It has no try/catch.
2. include/mpcabi/rpc/channel.hpp:83-101: `send` drops out of its wait loop once `isClosedForSend(side)` is true and then throws `TransportError` through `throwClosedTransport` (line 96). `isClosedForSend` is `localClosed || peerClosed` (343-346). For the Server side, `peerClosedFlag` is `state_->clientClosed` (337-340), which lives in shared memory (wire.hpp:205).
3. channel.hpp:59-62 and 174-183: `~SharedChannel` calls `close(side_)`, which stores `clientClosed=1`. The server owns the mapping, so its `state_` stays valid after the client unmaps.
4. runtime.hpp:415-444: `runServer` → `receiveOrPending` → `dispatchRequest` (441) → `sendResponse` (1022). Nothing checks `peerClosed` in between. The try/catch in `dispatchRequest` (1008-1021) covers only `dispatchRequestBody`. Nested requests on either side go through the same function (`dispatchWaitableRequest`, 1224-1229).
5. An exception leaving a `noexcept` function calls `std::terminate`. The build is C++17 with default exception handling (CMakeLists.txt:72, 81-105). The catch-all in `ServerSessionThread::runThread` (remote.hpp:654-670) never sees the exception, because termination happens at the `sendResponse` boundary. Every session is a thread in the one server process (remote.hpp:614-931), so all clients' s

Verifier: confirmed (high): I traced the code and found no guard, invariant or documented decision that makes this safe.

1. The exception source. include/mpcabi/rpc/runtime.hpp:1093-1096 declares `void sendResponse(const WireMessage& response) noexcept { channel_.send(side_, response); }`. include/mpcabi/rpc/channel.hpp:83-101 (`send`) throws whenever `isClosedForSend(side)` is true (lines 90-97). channel.hpp:343-346 defines that as `localClosed(side) || peerClosed(side)`, so a closed peer always throws, even when the queue is not full. `throwClosedTransport` (channel.hpp:370-374) throws `TransportError`. Closure is published by `~SharedChannel` → `close(side_)` (channel.hpp:59-62, 174-183).

2. The language rule. C++17 [except.spec]/9 says that when the handler search reaches a non-throwing function, `std::terminate` is called. The search hits `sendResponse` before it reaches any outer catch, so the catch-all in `ServerSessionThread::runThread` (remote.hpp:654-670) and the `TransportError`/`peerClosed` handler in `runServer` (runtime.hpp:426-433) can never run. That `runServer` handler only covers `receiveOrPending` anyway; `dispatchRequest` at line 441 is outside it. No EH flags are overridden (CMakeLists.txt:81-106), so MSVC uses CMake's default /EHsc, which also enforces noexcept with terminate.

3. Reachability. `dispatchRequest` (runtime.hpp:1003-1023) catches exceptions only around `dispatchRequestBody`, then always calls `sendResponse` at line 1022. This is the only response path for both sides

## [confirmed] [high] A `Remote` destroyed after its thread's thread-local teardown (e.g. static storage) uses the already-destroyed `thread_local` `threadStates_` vector
include/mpcabi/rpc/runtime.hpp:97 (scope rpc-runtime)

Per-thread frame state lives in `static thread_local std::vector<RuntimeThreadState> threadStates_` (lines 1469 and 1473). `~Runtime` always calls `releaseCurrentThreadState()` (line 97), which iterates and erases that vector. If callbacks are still registered, `Remote::close()` also makes RPCs first (`releaseRemoteCallback` → `callFunction` → `threadState()`, which can `push_back`).

The C++ standard destroys a thread's `thread_local` objects before objects with static storage duration, and glibc's `exit()` runs `__call_tls_dtors` first. So a `Remote` with static storage duration that is still open when `main` returns runs `~Runtime` after the main thread's `threadStates_` is already gone. That includes a global, a namespace-scope `unique_ptr` like `gRemote` in `examples/vector_math/vector_math_remote.cpp`, or a function-local static singleton. A `thread_local` `Remote` constructed before its thread first used the runtime has the same ordering problem at thread exit.

libstdc++'s `~vector` frees the buffer but leaves `_M_start`/`_M_finish` pointing at it. `releaseCurrentThreadState` then walks freed memory, calls `lock()` on the dead `weak_ptr`, and destroys it a second time in `erase()`. That double release drops the weak count of `threadStateOwner_`'s control block to zero and frees it while the `shared_ptr` member still uses it. Alternatively, the roughly 259 KiB buffer was mmapped and is already unmapped, so the access faults.

MSVC's STL nulls the vector's pointers in its destructor, which hides the problem on Windows. The Linux tests have not been run.

Failure scenario: On Linux with glibc and libstdc++:

`std::unique_ptr<mpcabi::Rpc::Remote> g; int main(){ g = std::make_unique<mpcabi::Rpc::Remote>(mpcabi::Rpc::connect(ep, mpcabi::UseTypes<>{})); g->get<int(*)(int)>("addOne")(1); return 0; }`

At exit, the main thread's `threadStates_` is destroyed first. The static `unique_ptr` then runs `~Remote` → `~Runtime` → `releaseCurrentThreadState()` on the destroyed vector. The result is SIGSEGV or heap corruption: a double weak release, then a use-after-free of the control block when `threadStateOwner_` is destroyed.

The `vector_math` facade does the same whenever a program exits without calling `vector_math::shutdown()`. Buffered stdout can be lost, because the crash happens before stdio is flushed.

Suggested fix: Do not touch `thread_local` state from `~Runtime` after thread-local teardown. For example, keep a `thread_local` 'alive' flag cleared by a sentinel's destructor and skip the cleanup once it is cleared. Or keep per-thread state inside the `Runtime` (a map keyed by thread id, under a mutex) instead of in a `thread_local` container. Document that a `Remote` must be closed before exit.

Verifier: confirmed (medium): I traced the code on each platform. No guard, sentinel or documented rule prevents the access, so the finding stands.

**Code path**
1. `include/mpcabi/rpc/runtime.hpp:94-98`: `~Runtime` always calls `releaseCurrentThreadState()`.
2. That function (`runtime.hpp:720-738`) walks `threadStates_` without any liveness check. It calls `read->owner.lock()` at line 726 and `threadStates_.erase(write, end())` at line 737.
3. `threadStates_` is declared at `runtime.hpp:1469` and defined at `runtime.hpp:1473` as `inline thread_local std::vector<RuntimeThreadState> threadStates_{}`.
4. Grep shows nothing outside `runtime.hpp` touches it. There is also no `atexit`, sentinel or alive flag anywhere in the project.

**Why the vector is non-empty at exit**
- Every `callFunction` call (`runtime.hpp:348`) goes through `threadState()` (`runtime.hpp:682-697`), which does `push_back` once per (thread, runtime) pair.
- An entry is removed only when its owner has expired (prune, lines 700-717) or by `~Runtime`.
- So after any RPC from `main`, through `get<>` or `ManualCall::invoke` (`manual_call.hpp:128/134`), the main thread's vector holds one live entry until the `Runtime` dies.

**Element size**
- `CallbackTypeId` is `std::array<char,512>` (`ids.hpp:29`), so a `CallbackLease` is 516 B.
- A `LocalFrame` is 8,280 B (`MaxCallbackSlotCount=16`, `limits.hpp:44`).
- `RuntimeThreadState` holds 32 frames (`MaxFrameDepth`, `limits.hpp:56`) plus a 16 B `weak_ptr` and 24 B of scalars: 265,000 B (about 259 K

Verifier: confirmed (medium): The core claim holds. No guard, design rule or documented limitation stops it.

1. **Unconditional access.** `~Runtime` always calls `releaseCurrentThreadState()` (include/mpcabi/rpc/runtime.hpp:94-98). That function iterates and erases `threadStates_` (runtime.hpp:720-738). `threadStates_` is `inline thread_local std::vector<RuntimeThreadState>` (runtime.hpp:1469, 1473), so its destructor runs at thread exit. Nothing in the repo guards it; the only uses are at runtime.hpp:682-738.

2. **The entry exists.** The first call a thread makes through a runtime adds an entry: `callFunction` → `threadState()` → `push_back` (runtime.hpp:348, 682-697). This happens from the trampoline (remote.hpp:137/142) and from `ManualCall::invoke` (manual_call.hpp:128/134). The entry is never expired while the runtime is alive, so the vector is non-empty when TLS teardown runs.

3. **Ordering is guaranteed.** C++17 [basic.start.term]/1: thread-storage destructors of the exiting thread strongly happen before any static-storage destructor starts, and returning from `main` calls `exit`. glibc's `exit` → `__run_exit_handlers(..., run_dtors=true)` runs `__call_tls_dtors` first (the `run_dtors` parameter is visible in glibc stdlib/exit.h:83-85 as bundled with zig). The Windows UCRT does the same (Windows Kits 10.0.26100.0 ucrt/startup/exit.cpp:214-224: "All thread_local destructors are sequenced before any atexit calls or static object destructors").
   - A namespace-scope or function-local static `Remot

## [confirmed] [medium] Final Return can be lost: the empty-queue check and the peer-closed check in `waitForReturn` are not atomic
include/mpcabi/rpc/runtime.hpp:979 (scope rpc-runtime)

When `tryReceiveForWait` returns false, the loop checks `channel_.peerClosed()` and throws `TransportError` (lines 977-981). The empty check runs under the queue mutex; the closed check is a separate acquire load afterwards. The peer can enqueue its final Return and then publish closure between the two. The waiter then throws even though the Return is sitting in the queue.

The same applies to pending: another client thread can park this thread's Return after this thread's `tryTakePendingForWait` but before its closed check.

`docs/synchronization.md` (lines 96 and 131) promises that queued messages stay drainable and that 'the final return cannot be lost merely because teardown follows immediately afterward'. The blocking `receive()` path keeps that promise; this polling waiter does not.

Failure scenario: README example: the client calls `shutdown()`.
1. The client thread's `tryReceive` returns false just before the session thread enqueues the Return, and the client thread is preempted.
2. The server main loop sees `stopRequested`. `requestStop()` and `~Server` join the session and destroy its `Runtime`, and `~SharedChannel` sets `serverClosed`.
3. The client resumes, reads `peerClosed == true`, and `shutdown()` throws `TransportError`.

In the README client that exception is uncaught and terminates the program. The failure is intermittent and gets more likely under CPU load or with several client threads.

Suggested fix: After seeing `peerClosed`, run `tryTakePendingForWait` and `tryReceiveForWait` once more, and throw only if both are still empty. Closure is published after the final enqueue, so one re-check after the acquire load is enough.

Verifier: confirmed (medium): The reported race is real. Nothing in the code prevents it.

**Client path, traced from the README call.**
- `shutdown()` (README.md:92-97; examples/readme/peer.cpp:177-179) goes to `RemoteFunctionPointerSlot::invoke` (include/mpcabi/rpc/remote.hpp:117-144), then `Runtime::callFunction` (include/mpcabi/rpc/runtime.hpp:346-373), which sends and then calls `waitForReturn` (runtime.hpp:959-1000). Every typed client RPC uses this polling waiter. The client never uses the blocking `receive()`.
- runtime.hpp:977 calls `tryReceiveForWait`, which calls `SharedChannel::tryReceive` (include/mpcabi/rpc/channel.hpp:151-171). The queue-mutex guard only lives inside that function. It checks `isEmpty`, returns false, and the guard destructor then releases the mutex.
  - On Windows, that release step is `ReleaseMutex` plus two `CloseHandle` calls (src/thread/windows/shared_sync.cpp:119-125, 136-142, 165-171). Those are syscall preemption points.
- runtime.hpp:979 then calls `peerClosed`, a lock-free acquire load of `serverClosed` (channel.hpp:186-189, 337-340). Line 981 throws. Neither the queue nor pending is checked again.

**Server path.**
- `dispatchRequest` calls `sendResponse`, which calls `channel_.send` (runtime.hpp:1003-1023, 1093-1096; channel.hpp:83-101). The Return is pushed under the s2c mutex and the mutex is released.
- The README server (README.md:73-78, peer.cpp:70-79) then runs `requestStop()`, `~Server` (remote.hpp:706-711) and the accept loop's `stopSessions()` (remote.hp

## [confirmed] [medium] Peer-supplied `errorText` is used as a C string without checking for a NUL terminator (out-of-bounds read)
include/mpcabi/rpc/runtime.hpp:380 (scope rpc-runtime)

`throwIfFailureResponse` builds `RpcError{response.errorText.data()}` (line 380), which goes through `std::runtime_error(const char*)` and therefore `strlen`. `response` is a byte-for-byte copy of the peer's message (`waitForReturn`, lines 970 and 990), and nothing checks that the 128-byte `errorText` contains a NUL.

`errorText` is the last member of `WireMessage`, so the scan runs past the end of the heap allocation made by `make_unique<WireMessage>`. `SECURITY.md` requires peer-originated wire fields to be treated as untrusted and range-checked. The sending side's `copyTruncatedCString` only protects against honest peers.

Failure scenario: A misbehaving or buggy server answers a call with `kind = Failure`, `responseToFrameId` = the waited frame, and `errorText` filled with 128 non-zero bytes. `callFunction` → `performReturnedArgumentCopyBacks` → `throwIfFailureResponse` then reads out of bounds through `strlen`. This is undefined behaviour: a crash if the allocation ends at a page boundary, or adjacent heap bytes copied into the exception message, which may be logged or, during nested dispatch, copied into the next Failure.

Suggested fix: Bound the length, e.g. `std::string(p, strnlen(p, errorText.size()))`, or add an `RpcError` constructor that takes a pointer and length. Alternatively, force `errorText.back() = '\0'` when a message is received.

Verifier: confirmed (low): Code path (identical on Windows and Linux, all header-only):
1. Public entry: the remote stub invoke (include/mpcabi/rpc/remote.hpp:142) or ManualCall::invoke (include/mpcabi/rpc/manual_call.hpp:134) calls Runtime::callFunction. callFunction (include/mpcabi/rpc/runtime.hpp:369-371) does `auto response = std::make_unique<WireMessage>(); waitForReturn(frame, nullptr, *response); performReturnedArgumentCopyBacks(*response, writer);`.
2. The channel dequeue is a raw struct copy with no sanitization: SharedChannel::tryReceive → popLocked `message = queue.messages[queue.head];` (include/mpcabi/rpc/channel.hpp:151-171, 415-420). waitForReturn then copies it into the response with `response = *message;` (runtime.hpp:970 and 990). The only acceptance test is isReturnFor (runtime.hpp:1170-1174), which checks that the kind is Return/Failure and that responseToFrameId matches.
3. performReturnedArgumentCopyBacks calls throwIfFailureResponse first, before any extent validation (runtime.hpp:387; decodeReturnValue at 399 does the same, which covers invokeRemoteCallback at 339-341). That runs `throw RpcError{response.errorText.data()};` (runtime.hpp:380). RpcError(const char*) passes the pointer to std::runtime_error{message} (include/mpcabi/rpc/error.hpp:46), which requires a NUL-terminated string; the MSVC, libstdc++ and libc++ implementations all call strlen on it.
4. No guard on any path: errorText is written only by the sender (runtime.hpp:1015 and 1020) and appears elsewhere only in a 

## [confirmed] [medium] Peer-controlled parent links can form a cycle; `isDescendantOrDirectChild` then spins forever while holding the runtime mutexes
include/mpcabi/rpc/runtime.hpp:1310 (scope rpc-runtime)

`recordIncomingParent` stores the frame-to-parent link from every incoming request, with no validation, and the first record wins (lines 1201-1207 and 1273-1288). `isDescendantOrDirectChild` then walks those links with no step limit while holding `parentMutex_` (lines 1310-1335). When it is reached through `tryTakePendingForWait`, `pendingMutex_` is held as well.

A single request whose `parentFrameId` equals its `frameId`, or two requests whose links point at each other, makes the walk loop forever. The spinning thread never returns to the `peerClosed` check, so the peer exiting does not recover it. Every other thread using that `Runtime` then blocks on `parentMutex_` or `pendingMutex_`.

A peer that simply stops answering does not cause this: closing the channel would release the waiter. The README lists isolating and supervising a separate process as a main use case, which is exactly the setting where the peer may misbehave.

Failure scenario: A client thread waits on frame W in conversation C. The server knows C from the request it is serving.

1. The misbehaving server sends a FunctionCall with `conversationId = C`, `frameId = X`, `parentFrameId = X`, where X ≠ W.
2. `recordIncomingParent` stores X→X.
3. `classifyForWait` → `canDispatchWhileWaiting` → `isDescendantOrDirectChild(X, W)` spins forever at 100% CPU, holding `parentMutex_`.

Killing or closing the server never releases it, and the client's other RPC threads deadlock on the runtime mutexes.

Suggested fix: Reject a record whose parent equals its frame, and any record for an already-known frame id with a different parent. Bound the walk (for example by `MaxFrameDepth` hops, or by `parents_.size()`) and return false when the bound is exceeded.

Verifier: confirmed (low): Traced path (client side; runtime.hpp has no platform-specific code, so Windows and Linux behave the same):

1. Entry: `RemoteFunctionPointerSlot::invoke` (include/mpcabi/rpc/remote.hpp:117-143) calls `Runtime::callFunction` (include/mpcabi/rpc/runtime.hpp:346-373). That allocates frame W with `allocateFrame` (882-887), so W->NoFrame is recorded. The `FrameScope` (367) pushes the frame, making frameDepth 1. Then `waitForReturn(W)` runs (959-1000).

2. `tryReceiveForWait` calls `SharedChannel::tryReceive` (include/mpcabi/rpc/channel.hpp:151-171). It copies the header raw, with no validation. Every header field is peer-written shared memory (include/mpcabi/rpc/wire.hpp:31-53).

3. runtime.hpp:986 calls `recordIncomingParent` (1201-1207), then `recordParent(X, X)` (1273-1288). The only checks are `frame != NoFrame` and "first record wins". `parent == frame` is accepted. For an unused X (for example 0xFFFFFFFFFFFFFFFF), X->X is inserted.

4. runtime.hpp:987 calls `classifyForWait` (1210-1221). `isReturnFor` is false for a FunctionCall, so it calls `canDispatchWhileWaiting` (456-477). The guards there are: request kind (yes), frameDepth != 0 (it is 1), and the CallbackCall destination check (skipped for FunctionCall). The `conversationId` check passes because the peer echoes C from the client's own request. Line 476 then calls `isDescendantOrDirectChild(X, W)`.

5. `isDescendantOrDirectChild` (1310-1335) locks `parentMutex_` (1312). Then `while (frame != NoFrame)`: X != W, the rec

## [confirmed] [medium] Callback handlers are destroyed while `callbacksMutex_` is held; a handler whose destructor uses the same `Runtime` self-deadlocks on Linux
include/mpcabi/rpc/runtime.hpp:239 (scope rpc-runtime)

Two places hold `callbacksMutex_` while `CallbackStore` destroys a handler:
- `unregisterCallbackObject` (lines 237-241), via `releaseObject`.
- `~CallbackObjectInvocationScope` (lines 598-602), via `releaseObjectInvocation`.

Both reach `destroyObject` (`callback.hpp` lines 567-572), which runs the user's handler destructor. `docs/synchronization.md` lists `callbacksMutex_` as 'no transport waits', and checklist item 6 forbids callbacks, RPC calls or other unbounded work under a bookkeeping mutex.

If a handler owns something whose destructor uses the same `Remote`, that destructor makes an RPC while `callbacksMutex_` is held. Examples are a captured `RemoteCallbackGuard`, or an object that closes a remote handle. It then locks `callbacksMutex_` again, in `forgetMaterializedCallbackExport` or `unregisterCallbackObject`.

On POSIX, `LocalMutex` is a non-recursive `PTHREAD_PRIO_INHERIT` mutex, and glibc blocks forever a thread that relocks a PI mutex it already owns. On Windows it is a recursive `CRITICAL_SECTION`. The code therefore appears to work on Windows, but it still blocks every other thread's callback bookkeeping for the length of the RPC.

Failure scenario: `auto inner = remote.registerCallbackWithGuard<Callback>("Callback", h1); auto outer = remote.registerCallbackWithGuard<Callback>("Callback", [keep = std::move(inner)](mpcabi::CallbackCall&, int v) noexcept { return v; }); outer.reset();`

Unregistering `outer` reaches `Runtime::unregisterCallbackObject`, which locks `callbacksMutex_` and deletes the lambda. The captured guard's destructor then calls `releaseRemoteCallback`, an RPC made under the lock. `forgetMaterializedCallbackExport` then relocks `callbacksMutex_`.

On Linux the thread hangs forever, and every later callback dispatch, import or frame pop on that `Runtime` blocks behind it.

Suggested fix: Do not destroy handlers under the lock. Have `releaseObject`/`releaseObjectInvocation` detach the handler pointer and its destroy function and return them, then call destroy after the guard is released.

Verifier: confirmed (medium): Traced from the public API with no guard on the way.
(1) outer.reset() -> Remote::unregisterCallback (include/mpcabi/rpc/remote.hpp:603-607). It takes and releases callbackRegistrationsMutex_ (remote.hpp:370-386), then releaseCallbackRegistration makes the release RPC with no lock (remote.hpp:530) and calls Runtime::unregisterCallbackObject (remote.hpp:536).
(2) unregisterCallbackObject locks callbacksMutex_ (include/mpcabi/rpc/runtime.hpp:239). releaseObject finds dispatchCount==0 and calls destroyObject (include/mpcabi/rpc/callback.hpp:442-449), which runs object.destroy -> delete THandler* (callback.hpp:571, 584) while the lock is held.
(3) Nothing restricts the handler type: no static_assert or trait in Remote::registerCallback, Runtime::exportCallbackHandler or CallbackStore::exportHandler, and `new HandlerType{std::forward<THandler>(handler)}` (callback.hpp:408) move-constructs a move-only closure. The scenario compiles. Destroying the closure destroys the captured RemoteCallbackGuard, whose reset() calls Remote::unregisterCallback(P1). callbackRegistrationsMutex_ is free at that point and P1's ownerCount is 1, so releaseCallbackRegistration -> releaseRemoteCallback -> callFunction runs, which is an RPC under callbacksMutex_.
(4) The first relock is earlier than the report says: the nested callFunction's FrameScope (runtime.hpp:367) calls popFrame on exit, and popFrame unconditionally locks callbacksMutex_ (runtime.hpp:914). So any RPC from a handler destructor relocks,

## [confirmed] [medium] Callback stub pointers alias across server sessions; a stored pointer runs whichever session is currently dispatching
include/mpcabi/rpc/runtime.hpp:1565 (scope rpc-runtime)

Each server session has its own `Runtime` and `CallbackStore`, but the stub functions (`CallbackStub<T, k>::call`) are process-global. `__mpcabi_materialize_callback` takes the first free slot in the current session's store and returns `registry_->callbackSlotById(typeId, slot)` (lines 1139-1150). So two clients that each register one callback both get the same server pointer (slot 0).

When a stub runs, it resolves the slot through `Runtime::current()`, i.e. the session the current thread is dispatching (lines 1560-1565 and 1599-1605). `invokeRemoteCallback` never looks at the binding's stored conversation or frame. The same pointer value therefore calls a different client's callback depending on which session is executing.

This contradicts `docs/callbacks.md`, which presents `CallbackStubSet<T, Count>` as 'the maximum number of simultaneously materialized callback pointers for that signature in one process'. In practice each session gets `Count` slots and the pointer values alias. The docs never warn that a server must not keep a callback pointer beyond the session it arrived on.

Failure scenario: The server declares `CallbackStubSet<OnEvent, 4>`. `subscribe(OnEvent)` appends the pointer to a global list, and `publish()` calls every stored pointer.

Clients A and B each subscribe one callback, so the list holds the same slot-0 pointer twice. When A calls `publish()`, both entries resolve against A's session: A's callback runs twice and B's never runs. If B also holds slot 1 and A has a different callback in its own slot 1, A's callback receives the event meant for B, which is cross-client delivery. Unsubscribing by pointer can remove the wrong client's entry.

Suggested fix: Either allocate stub slots process-wide, so each pointer value maps to exactly one session's binding, or record the owning `Runtime` in the binding and fail when it is invoked from another session. Document that callback pointers are session-scoped.

Verifier: confirmed (low): The code path is as reported, and no guard prevents it.

1. **Each session has its own store; the stub pointers are shared.**
   - `include/mpcabi/rpc/remote.hpp:618-623`: every `ServerSessionThread` builds its own `Runtime`, all from the same `Server::runtimeRegistry_` (`remote.hpp:822, 912`).
   - `include/mpcabi/rpc/runtime.hpp:1433`: `CallbackStore callbacks_` is a member of each `Runtime`.
   - `include/mpcabi/rpc/callback.hpp:320-332` registers `&CallbackStub<T,i>::call` for i in [0, Count) into that one registry.
   - `include/mpcabi/rpc/traits.hpp:284-291`: `callbackSlotById` returns `entry.slots[slotIndex]`.

2. **Two clients get the same pointer value.**
   - `callback.hpp:471-491`: `bindSlot` takes the first index that is free in *this* store. Nothing is counted process-wide.
   - `runtime.hpp:1135-1152`: `__mpcabi_materialize_callback` binds in the current session's store and returns `callbackSlotById(typeId, slotIndex)`. Clients A and B therefore both receive `CallbackStub<T,0>::call`.
   - The materialize binding gets no frame lease, so it lasts across calls.
   - When a client passes the pointer to `subscribe(cb)`, the path is: `CallWriter::writeCallback` (`runtime.hpp:1532`) → `exportCallback` → descriptor. On the server, `readArgument` (`traits.hpp:499`) → `readCallback` → `importCallback` (`runtime.hpp:268-301`). `findSlotForObject` finds the existing binding and returns the same stub, again with no lease.

3. **The stub resolves against whichever session is

## [unverified] [low] About 259 KiB and 193 KiB temporaries on the native stack in `threadState()` and `requestStop()`
include/mpcabi/rpc/runtime.hpp:693 (scope rpc-runtime)

`threadState()` builds `RuntimeThreadState state{}` on the native stack (line 693) before `push_back`. That object holds 32 `LocalFrame` entries of 16 `CallbackLease` each; a `CallbackLease` is 516 bytes because `CallbackTypeId` is 512 bytes. The result is about 265,000 bytes zero-filled on the stack, the first time each thread touches each `Runtime`.

`requestStop()` (line 450) puts a whole `WireMessage` on the stack: three 64 KiB payload arrays, about 197,648 bytes. It is called from `~Runtime`, `Remote::close` and `~ServerSessionThread`.

Every other `WireMessage` in this file is heap-allocated. `docs/synchronization.md` treats native stack use as a liveness requirement (about 1 MiB per Windows worker; CI runs with `ulimit -s 1024`).

Failure scenario: On musl-based Linux such as Alpine (default thread stack 128 KiB), the first RPC on any `std::thread` overflows the stack and crashes. That includes every server session thread on its first dispatch (`pushFrame` → `threadState`). The same happens on any thread created with a stack smaller than about 300 KiB, or when a thread first touches a second `Remote` from deep inside nested callback dispatch.

Suggested fix: Construct the slot in place, e.g. `threadStates_.emplace_back(); threadStates_.back().owner = threadStateOwner_;`. For `requestStop`, use a preallocated member `WireMessage` or a nothrow heap allocation, since only the header matters for Stop. Consider storing a type index in `LocalFrame::leases` instead of a 512-byte name.

## [unverified] [low] Parent records leak on throwing paths, contrary to the documented frame-record invariant
include/mpcabi/rpc/runtime.hpp:352 (scope rpc-runtime)

`docs/synchronization.md` says outgoing request frames 'record their parent while active' and that parent records must not accumulate for the lifetime of a runtime. On throwing paths they do:
- `callFunction` and `invokeRemoteCallback` call `allocateFrame` → `recordParent` (lines 352 and 327) before `FrameScope` exists. If `pushFrame` throws 'maximum frame depth exceeded' (line 895), `popFrame` never runs and the record is never removed.
- Requests recorded by `recordIncomingParent` (line 986) leak the same way when their dispatch fails in `pushFrame`, or when `parkPending` throws and drops them.

`parents_` is scanned linearly under `parentMutex_` on every `recordParent` and every ancestry step, so leaked records also slow down every message.

Failure scenario: A callback chain that recurses past `MaxFrameDepth` (32), retried in a loop, adds one permanent `ParentRecord` per failed attempt on the caller side. A peer that floods requests while the pending buffer is full adds one per dropped message. Memory and per-message CPU grow without bound for the life of the `Runtime`.

Suggested fix: Record the parent inside `FrameScope` after `pushFrame` succeeds, or use a scope guard that calls `forgetParent` if anything throws before the frame is pushed. Remove the incoming record when a request is dropped or its dispatch fails before `pushFrame`.

## [confirmed] [critical] Materialized callbacks are tied to the thread that registered them: passing one from another thread deadlocks the caller and the server session
include/mpcabi/rpc/remote.hpp:335 (scope rpc-remote-server)

Remote::registerCallback materializes the stub with an RPC sent from the registering thread. The server's __mpcabi_materialize_callback handler binds the slot with ownerThreadId = activeRequestSourceThreadId, which is the logical id of the client thread that registered (runtime.hpp:1143-1147). When the pointer is later passed as an argument, importCallback finds and reuses that binding without rebinding it. invokeRemoteCallback stamps every CallbackCall with destinationThreadId = binding.ownerThreadId (runtime.hpp:331). On the client, canDispatchWhileWaiting rejects a CallbackCall whose destinationThreadId differs from the waiting thread (runtime.hpp:467-471). So the thread that made the call parks the message. The registering thread can never dispatch it either: it is not waiting, and if it were, the conversation check (runtime.hpp:472) would fail. Established waits have no timeout and no closure is published. The result is that the calling thread, the server session worker (stuck in waitForReturn) and later the Server's session join all block forever. This contradicts architecture.md: the CallbackCall belongs to the caller's conversation and is nested directly below the frame it is waiting on. It also contradicts the vector_math README, which says call sites behave like the local implementation after initialize(). No documentation mentions thread affinity, and every test registers and calls on the same thread.

Failure scenario: vector_math remote mode: the main thread calls vector_math::initialize(config), which registers OnRange/Predicate with registerCallbackWithGuard. A std::thread then calls vector_math::visit_ranges_until(file, 4, config.onRange). The server stub sends a CallbackCall addressed to the main thread. The worker's waitForReturn parks it and polls every 1 ms forever, and the server session waits forever for the callback return. Minimal form with the test fixtures: `auto g = remote.registerCallbackWithGuard<Callback>("Callback", h); std::thread t{[&]{ callRemote(10, g.get()); }}; t.join();` never returns. The same code works when registration and call happen on one thread.

Suggested fix: Address a callback invocation to the thread that is waiting in the triggering conversation, not the registration thread. For example, in invokeRemoteCallback use the source thread of the request currently being executed (threadState().activeRequestSourceThreadId on the server). Alternatively, drop the destinationThreadId test for CallbackCall, since the conversation and ancestry checks already identify the waiter. Add a test that registers on one thread and calls from another.

Verifier: confirmed (high): Traced end to end; no guard prevents the hang.

1) Registration on thread A: remote.hpp:335 -> materializeRemoteCallback (runtime.hpp:245-251) -> callFunction sends FunctionCall with sourceThreadId = A's logical id (runtime.hpp:360). Logical ids are a per-thread unique counter (src/thread/context.cpp:15-21). Nothing in the library calls setCurrentThreadContext (grep: only tests/test_thread.cpp).

2) Server: dispatchRequestBody installs RequestSourceThreadScope(message.sourceThreadId) (runtime.hpp:1047, 565-569). The materialize handler binds the slot with ownerThreadId = activeRequestSourceThreadId = A (runtime.hpp:1143-1147). The binding is not frame-leased, so it lives until __mpcabi_release_callback.

3) Thread B calls a callback-taking function. writeArgument -> writeCallback -> exportCallback -> findRegisteredCallbackDescriptor has no thread check (traits.hpp:474-477; runtime.hpp:1531-1540, 170-183, 771-791). frameDepth==0, so a new conversation C2 is allocated (runtime.hpp:349-361).

4) Server dispatch: readArgument -> readCallback -> importCallback. findSlotForObject returns the registration binding, and the stub is returned without rebinding (runtime.hpp:285-300; callback.hpp:505-517).

5) Stub -> invokeRemoteCallback sends a CallbackCall with conversation C2, parent = B's frame F2, and destinationThreadId = binding.ownerThreadId = A (runtime.hpp:318-331). It then waits in waitForReturn with no timeout (runtime.hpp:340, 959-1000).

6) Client B in waitForReturn(F2): th

Verifier: confirmed (high): I traced the reported path end to end and could not refute it. Nothing in the language, the OS, the docs or the code prevents it.

1. Registration on thread A. remote.hpp:329-335 calls materializeRemoteCallback (runtime.hpp:245-251), which goes through callFunction. Because A has frameDepth 0, the request gets a new conversation and sourceThreadId = A (runtime.hpp:349-361).

2. Server side of registration. dispatchRequestBody sets RequestSourceThreadScope(sourceThreadId) (runtime.hpp:1047). dispatchInternalFunction then binds the slot with ownerThreadId = activeRequestSourceThreadId = A (runtime.hpp:1143-1147). This binding is not a frame lease, so it outlives the materialize frame (popFrame, runtime.hpp:915-918, releases only leases).

3. Thread ids differ. By default every OS thread gets its own logical id from an atomic counter in thread_local storage (src/thread/context.cpp:15,21,37-44), so A != B.

4. Call on thread B. writeArgument for a function pointer becomes writeCallback, then exportCallback, then findRegisteredCallbackDescriptor (traits.hpp:474-477; runtime.hpp:170-183, 771-791). It sends only {typeId, objectId}, with no thread information. B is at frameDepth 0, so it starts a new conversation C_B with sourceThreadId = B.

5. Server import. importCallback finds the existing binding for that objectId and neither rebinds it nor updates the owner (runtime.hpp:286-294).

6. Callback message. invokeRemoteCallback copies the binding and stamps the CallbackCall with dest

## [confirmed] [high] sendResponse is noexcept but SharedChannel::send throws on peer closure, so a disconnecting client std::terminate()s the whole server
include/mpcabi/rpc/runtime.hpp:1093 (scope rpc-remote-server)

Runtime::sendResponse is declared noexcept and calls channel_.send() directly. Since the 0.17.2 close-state change, send() throws TransportError whenever either closure flag is set (channel.hpp:90-97). This includes the documented case where a blocked producer wakes because the peer closed. dispatchRequest (runtime.hpp:1003-1023) wraps only dispatchRequestBody in try/catch; the response send sits outside it. The exception therefore hits a noexcept boundary and std::terminate runs. ServerSessionThread::runThread's try/catch (remote.hpp:654-670), meant to stop exceptions escaping the worker, never sees it. Any peer that publishes clientClosed while one of its requests is still executing aborts the server process and every other client's session. SECURITY.md treats peers as untrusted, and the close flag is a plain word in shared memory. On Windows, a failure of CreateMutexA/CreateSemaphoreA in the Ref constructors inside send takes the same path.

Failure scenario: The server binds `int slow(int)`, which sleeps 200 ms. The client keeps its Remote in a global, as the vector_math facade does with gRemote. A detached worker thread calls slow(1), and 50 ms later main calls std::exit(0). The static destructor runs Remote::close, then runtime_.reset(), then ~SharedChannel, which sets clientClosed=1. When slow() returns, the server worker runs dispatchRequest, sendResponse and send; isClosedForSend is true, TransportError is thrown inside the noexcept function, and std::terminate kills the server and all its sessions. A raw peer can trigger this deterministically: ClientConnector::connect(), open SharedChannel as Client, send a FunctionCall frame, then call close(ChannelSide::Client).

Suggested fix: Make sendResponse non-throwing in fact: catch TransportError/SharedSyncError, drop the response when the peer is gone, record the last error and mark the runtime stopped. Alternatively, remove noexcept and have runServer treat a closed-peer send failure like a closed-peer receive (leave the loop). Add a test where the client closes while a server function is running.

Verifier: confirmed (high): I traced the full path and found nothing that refutes the finding.

1. The send path is outside any handler. Runtime::dispatchRequest (include/mpcabi/rpc/runtime.hpp:1003-1023) catches only around dispatchRequestBody (lines 1008-1021). It then calls sendResponse(*response) at line 1022, outside the try. sendResponse is declared `noexcept` at line 1093 and its body is just `channel_.send(side_, response);` (line 1095). It has no try/catch.

2. send() throws on closure. SharedChannel::send (include/mpcabi/rpc/channel.hpp:83-101) waits while `isFull(queue) && !isClosedForSend(side)` (line 90). It then does `if (isClosedForSend(side)) throwClosedTransport(...)` (lines 94-97). throwClosedTransport is `[[noreturn]]` and throws TransportError (lines 370-374). TransportError derives from RpcError, which derives from std::runtime_error (error.hpp:15,39). For the server side, isClosedForSend(Server) is `serverClosed || clientClosed` (lines 325-346). So a client flag written in shared memory is enough to make the server's send throw.

3. The request is still delivered after closure. receive() keeps draining queued messages after closure and throws only when the queue is empty (channel.hpp:114-122). runServer (runtime.hpp:415-444) wraps only receiveOrPending in try/catch and calls dispatchRequest without checking peerClosed. A FunctionCall queued before the client closed is therefore dispatched, and its response send throws.

4. Nothing can catch the exception. The exception leaves a noe

Verifier: confirmed (high): Traced end to end; all cited lines are accurate.
(1) include/mpcabi/rpc/runtime.hpp:1093-1096: `void sendResponse(const WireMessage& response) noexcept { channel_.send(side_, response); }`, no try/catch.
(2) include/mpcabi/rpc/channel.hpp:94-97: send throws TransportError via throwClosedTransport (370-374) when isClosedForSend (343-346 = localClosed || peerClosed). No catch inside send.
(3) runtime.hpp:1008-1021: dispatchRequest's try/catch covers only dispatchRequestBody; sendResponse at 1022 is outside it. It is reached from runServer:441 and dispatchWaitableRequest:1228. runServer's own try (422-434) wraps only receiveOrPending.
(4) C++17 [except.spec]/9: an exception reaching the outermost block of a non-throwing function calls std::terminate. That is guaranteed. There is no set_terminate in the library and exceptions are enabled (the code throws everywhere). The catch in ServerSessionThread::runThread (remote.hpp:654-670) is never reached.
Reachability:
- Remote::close (remote.hpp:220-229) calls runtime_.reset(); ~Runtime then destroys the channel, and ~SharedChannel (channel.hpp:59-62) calls close(Client), which sets clientClosed=1 (line 180) in server-owned shared memory. Nothing waits for in-flight calls.
- receive (channel.hpp:114-122) dequeues data even after peer closure, as documented in docs/synchronization.md:84,95. A request sent just before the client closes is therefore still dispatched, and its response send is then guaranteed to hit the closed check.
- Publ

## [confirmed] [high] Accepted sessions whose client never attaches are never reaped (a worker thread and about 9 MiB leaked per connect)
include/mpcabi/rpc/remote.hpp:829 (scope rpc-remote-server)

startSession creates the ServerSessionThread, whose worker blocks in an untimed SharedChannel::receive, and keeps it once tryCompleteAccept succeeds. The worker finishes only on a Stop message or a published closure, and reapCompletedSessions only collects sessions where finished() is true. Nothing limits the time between Accepted and the client opening its channel. If the client never opens it, or fails while opening it, the worker stays in sessions_ until the Server is destroyed. Each such worker pins a thread, the server-owned ChannelState (about 6 MiB: 2 x 16 WireMessages of about 193 KiB, sized by MaxQueueMessageCount whatever the configured capacity), the 3 MiB pending buffer and, on POSIX, an fd. None of these triggers needs a crash: (1) ClientConnector used on its own, which is public API; (2) a Remote whose client-side Runtime/SharedChannel construction throws after accept; (3) on POSIX, waitUntilAccepted (listener.hpp:587-591) throws on ETIMEDOUT without re-checking a slot the server has just moved to Accepted. Only sessions that were never attached leak. Sessions that disconnect cleanly are reaped.

Failure scenario: A health-check probe or misbehaving local client runs `for (;;) { mpcabi::ClientConnector c{"svc"}; static_cast<void>(c.connect()); }`. Every iteration makes the server create and keep a ServerSessionThread that is never reaped. After a few hundred iterations the server runs out of memory or threads. The same leak happens once per failed Remote construction after accept, for example a client with a mismatched build failing the channel size/ABI check in a retry loop.

Suggested fix: Give the server an attach deadline. For example, the client sets an 'attached' flag in ChannelState (or sends a hello frame), and the worker waits for the first message with a timeout equal to the handshake timeout, then finishes and closes if nothing arrives. Also re-check the slot state after a timed-out wait in waitUntilAccepted.

Verifier: confirmed (medium): I could not refute it. I traced the path in the code and found no guard, invariant or platform behaviour that stops it.

**Server side: the worker only exits on a Stop message, a published closure, or server teardown**
- `include/mpcabi/rpc/remote.hpp:822-832`: `startSession` builds the `ServerSessionThread`, pushes it into `sessions_`, and returns true as soon as `tryCompleteAccept` succeeds. After that nothing tracks whether the client attaches.
- `remote.hpp:654-670`: `finished_` is set only after `runServer` returns.
- `remote.hpp:868-893`: `reapCompletedSessions`, called only from `startSession`, removes only sessions where `finished()` is true.
- `include/mpcabi/rpc/runtime.hpp:415-444`: `runServer` leaves its loop only on `MessageKind::Stop`, or on a `TransportError` while `stopped_` or `peerClosed` is set.
- `runtime.hpp:1244-1256` leads to `include/mpcabi/rpc/channel.hpp:107-125`: `receive` waits on `notEmpty` with no timeout until the queue has data or `clientClosed`/`serverClosed` is set.
- The underlying waits are also untimed: `src/thread/windows/shared_sync.cpp:173-176` (`waitFor(INFINITE)`) and `src/thread/posix/shared_sync.cpp:199-205` (`pthread_cond_wait`).
- The client sets `clientClosed` only in `SharedChannel::close`, called from `~SharedChannel` (`channel.hpp:58-62,174-183`). A Stop message is sent only by `Runtime::requestStop` (`runtime.hpp:447-453`).
- So a client that never builds a complete client `SharedChannel` never sends anything. Only `~ServerSe

Verifier: confirmed (medium): The mechanism is confirmed. Nothing ends an accepted session before ~Server unless the client sends Stop or publishes clientClosed:
- remote.hpp:822-832: startSession builds a ServerSessionThread and keeps it once tryCompleteAccept returns true.
- remote.hpp:654-669: the worker only finishes when runServer returns.
- runtime.hpp:415-444 and 1244-1256: runServer calls receiveOrPending, which calls SharedChannel::receive.
- channel.hpp:114-117: receive waits on notEmpty with no timeout while the queue is empty and neither side is closed.
- remote.hpp:868-893: reapCompletedSessions only collects finished() sessions, and it runs only from startSession.
- Listener::accept (listener.hpp:239-259) never looks at Accepted slots that the client later sets back to Free (listener.hpp:654-666).
- The only exit is at server shutdown: ~ServerSessionThread (remote.hpp:628-635) sends Stop through Runtime::requestStop (runtime.hpp:447-453).

Sizes check out:
- One WireMessage is about 197,648 bytes (wire.hpp:92-150: 3 x 65536 plus about 1 KB).
- WireQueue always holds MaxQueueMessageCount=16 messages (wire.hpp:174, limits.hpp:62), whatever the configured capacity. Two queues make ChannelState about 6.0 MiB.
- pending_ (runtime.hpp:87) holds 16 value-initialized WireMessages, about 3.0 MiB of zeroed, resident memory.
- runServer allocates one more WireMessage (runtime.hpp:419), and there is a thread per session.
- On POSIX the mapping keeps its fd open (posix/shared_memory.cpp:194-195, 207-210)

## [confirmed] [high] registerCallback holds callbackRegistrationsMutex_ across the blocking materialize RPC, which can deadlock with concurrent callback handlers
include/mpcabi/rpc/remote.hpp:318 (scope rpc-remote-server)

The LocalMutexGuard on callbackRegistrationsMutex_ is taken at line 318 and held through runtime_->materializeRemoteCallback (line 335), an RPC with a blocking send and waitForReturn. On failure it is also held through releaseRemoteCallback (line 347), another RPC. synchronization.md (lock rules, checklist item 6) forbids running an RPC while a bookkeeping mutex is held. The server session is single-threaded: while it waits for a callback return it parks requests from other conversations (runtime.hpp:472). So a materialize request can wait for an arbitrarily long unrelated call, and every registerCallback, unregisterCallback and RemoteCallbackGuard::reset on the same Remote blocks behind it. If the unrelated call is waiting for a client callback whose handler uses the registration API, the threads deadlock in a cycle.

Failure scenario: Client threads A and B share one Remote, and the server function callGuardedCallback invokes its callback. B calls callRemote(1, cb.get()), and B's handler registers a nested guard or destroys one, as in test DispatchesNestedReentrantMaterializedCallbackAndCall. At the same time, A calls remote.registerCallbackWithGuard<Other>("Other", h). A takes callbackRegistrationsMutex_ and sends __mpcabi_materialize_callback. The session worker is inside B's call in waitForReturn and parks A's request, which is in another conversation. B's handler then blocks on callbackRegistrationsMutex_. A waits for the server, the server waits for B, and B waits for A, with no timeout. Server shutdown then hangs joining that session.

Suggested fix: Do not hold callbackRegistrationsMutex_ across RPCs. Look up a reusable registration under the lock and release it. Export and materialize without the lock. Re-lock to insert, re-checking for a duplicate created concurrently and releasing the extra one. Do the failure-path release outside the lock as well.

Verifier: confirmed (high): Traced end to end. No guard, timeout or design decision breaks the cycle.

1. A holds the lock across the RPC. The guard at include/mpcabi/rpc/remote.hpp:318 is unconditional and lives until the function returns at :356. The materialize RPC at :335 and the failure-path releaseRemoteCallback RPC at :347 both run inside it. materializeRemoteCallback (runtime.hpp:245-254) calls callFunction (runtime.hpp:346-373). Because A's frameDepth is 0, it gets a new conversation (runtime.hpp:349-350; ids come from fetch_add at channel.hpp:68-71). It sends, then calls waitForReturn (runtime.hpp:959-1000). That loop exits only on the matching Return/Failure, or on a TransportError when the peer has closed (runtime.hpp:979-981). It has no timeout and never checks stopped_.

2. The server worker parks A's request. Each session has a single worker thread (remote.hpp:618-623, 654-659). B's call to callGuardedCallback reaches CallbackStub::call (runtime.hpp:1556-1566), then invokeRemoteCallback (runtime.hpp:314-342), which sends a CallbackCall and waits in waitForReturn. A's materialize request arrives in a different conversation. canDispatchWhileWaiting returns false at runtime.hpp:472-475, so the request is parked (runtime.hpp:998, 1232-1241). It is only handled after B's whole call returns to runServer (runtime.hpp:1244-1256). Internal functions get no bypass: isInternalFunction is consulted only at dispatch time (runtime.hpp:1077).

3. The callback is routed to B. The slot's ownerThreadId is 

Verifier: confirmed (high): I traced the full wait cycle (thread A -> server session -> thread B -> A) and found no guard, timeout, platform guarantee or documented design choice that breaks it.

(1) A holds the lock across RPCs. The LocalMutexGuard at include/mpcabi/rpc/remote.hpp:318 stays in scope through runtime_->materializeRemoteCallback (line 335). On failure it is also held through runtime_->releaseRemoteCallback (line 347). materializeRemoteCallback calls callFunction("__mpcabi_materialize_callback") (runtime.hpp:245-254). A top-level call has frameDepth==0, so it allocates a fresh conversation (runtime.hpp:349-350; channel.hpp:68-71). A then polls in waitForReturn (runtime.hpp:959-1000), which ends only on a matching Return or on peerClosed (lines 977-984).

(2) The server parks A's request. Each session has one dispatch thread (remote.hpp:614-683; runServer at runtime.hpp:415-444). While that thread is inside B's callGuardedCallback, it waits in invokeRemoteCallback -> waitForReturn. There canDispatchWhileWaiting returns false for any other conversation (runtime.hpp:472-475), so A's request is parked (runtime.hpp:998). This is the documented rule in docs/architecture.md:22 and docs/synchronization.md:102. Internal __mpcabi_* functions are not exempt.

(3) B blocks on A's lock. The CallbackCall carries destinationThreadId = binding.ownerThreadId (runtime.hpp:331), and B's conversation and ancestry checks pass, so B dispatches the handler. A's waitForReturn cannot take it (destination and conve

## [confirmed] [high] RemoteCallbackGuard keeps a raw Remote*, so moving the Remote leaves guards dangling (use-after-free or leaked server stub slot)
include/mpcabi/rpc/remote.hpp:183 (scope rpc-remote-server)

registerCallbackWithGuard returns RemoteCallbackGuard{*this, pointer} (lines 269/278). The guard stores `Remote* remote_` (callback.hpp:668/715) and later calls remote_->unregisterCallback(pointer_) (remote.hpp:603-611). Remote is presented as movable, with a noexcept move constructor and assignment (lines 183-217). A move transfers callbackRegistrations_ to the new object but does not update outstanding guards. Afterwards a guard either: (1) calls unregisterCallback on the moved-from object, where runtime_ is null, so it silently does nothing and the server stub slot and client handler leak until the new Remote closes (CallbackStubSet capacities are small); or (2) dereferences freed memory if the moved-from object no longer exists. After move-assignment, a stale guard from the destination's old session can even release an unrelated live registration. Stub addresses of one server process are identical across sessions, and unregisterCallback matches on pointer bytes only. Test MovedRemoteKeepsCallbackRegistryAlive only registers after the move, so it does not cover this.

Failure scenario: `std::vector<mpcabi::Rpc::Remote> remotes; remotes.push_back(Rpc::connect(ep1, mpcabi::UseTypes<>{})); auto g = remotes[0].registerCallbackWithGuard<Callback>("Callback", h); remotes.push_back(Rpc::connect(ep2, mpcabi::UseTypes<>{}));` Reallocation move-constructs the Remote into new storage and frees the old buffer. When g is destroyed, RemoteCallbackGuard::reset dereferences the freed Remote. The same happens with `struct Conn { Remote remote; RemoteCallbackGuard<Cb> guard; };` returned or pushed by value.

Suggested fix: Make guards independent of the Remote's address. Options: have them hold a shared or weak control block owned by the Runtime (which does not move) plus a registration generation; make Remote non-movable and let callers use unique_ptr; or have the move operations invalidate or re-point outstanding guards.

Verifier: confirmed (medium): The guard stores the Remote's raw address:
- include/mpcabi/rpc/callback.hpp:668 builds the guard from a `Remote&` and keeps `Remote* remote_` (line 715).
- include/mpcabi/rpc/remote.hpp:266-279 returns `RemoteCallbackGuard<TCallback>{*this, pointer}`.
- RemoteCallbackGuard::reset() (remote.hpp:603-611) calls `remote_->unregisterCallback(pointer_)` whenever both fields are non-null. It has no validity check.

The move operations transfer state but never re-point guards:
- The noexcept move constructor and move assignment (remote.hpp:183-217) copy `callbackRegistrations_` into the destination and clear the source (lines 194, 214).
- The only back-pointer they fix up is the Runtime's registry pointer: `runtime_->rebindRegistry(registry_)` (lines 190, 210; runtime.hpp:139-143, commented "after its owning Remote has moved"). So moving a Remote is an intended, supported operation.
- A grep for `remote_` across include/ finds only the guard itself (callback.hpp:666-715, remote.hpp:605-609). Nothing tracks or updates outstanding guards.

Three failure paths, each traced:

1. **Silent leak (source object still alive).** `unregisterCallback` (remote.hpp:360-365) returns early when `runtime_ == nullptr`. A guard created before `Remote b{std::move(a)}` therefore releases nothing. The registration stays active in `b` with ownerCount 1 until `b.close()` calls `unregisterAllCallbacks` (lines 540-568). This contradicts docs/callbacks.md:34 ("Destroying the guard releases one ownership refer

Verifier: confirmed (medium): I tried to refute this and could not. Neither C++ semantics nor the docs make it safe.

1. **What the guard holds.** The guard stores the Remote's address: `RemoteCallbackGuard(Remote& remote, TCallback pointer) noexcept : remote_{&remote}` (include/mpcabi/rpc/callback.hpp:668) and the member `Remote* remote_;` (callback.hpp:715). It is created with `*this` (include/mpcabi/rpc/remote.hpp:269 and 278). `reset()` only checks for null and then calls `remote_->unregisterCallback(pointer_)` (remote.hpp:603-611).

2. **What a move does.** Remote has public noexcept move operations (remote.hpp:183-217). The move constructor hands `runtime_` and `callbackRegistrations_` to the new object and clears them in the source (remote.hpp:184-194). Nothing updates outstanding guards. A moved-from `std::unique_ptr` is guaranteed null ([unique.ptr.single.ctor]). So the source becomes a closed shell.

3. **Variant 1: the moved-from Remote is still alive.** A guard reset goes to the source, where `if (runtime_ == nullptr) return;` makes it a silent no-op (remote.hpp:362-365). The registration, its server stub slot and its handler stay alive in the destination until that Remote closes. This contradicts docs/callbacks.md:34: "Destroying the guard releases one ownership reference."

4. **Variant 2: the source storage is freed.**
   - Example: `std::vector<Remote>` growing from capacity 1 to 2 on both MSVC and libstdc++.
   - Because the move constructor is noexcept, `move_if_noexcept` moves the eleme

## [confirmed] [high] Lvalue-handler reuse is keyed only on the object's address, so a new handler at a reused address silently runs the old handler's copy
include/mpcabi/rpc/remote.hpp:321 (scope rpc-remote-server)

For lvalue handlers, registerCallback uses std::addressof(handler) as the identity key (callbackHandlerAddress, lines 441-451). findReusableCallbackRegistration matches only on callback type id and address. The runtime, however, stores a copy of the handler (CallbackStore::exportHandler: `new HandlerType{std::forward<THandler>(handler)}`, callback.hpp:408), so the registration outlives the object whose address is its key. A later lvalue handler of the same callback signature at the same address counts as 'the same lvalue callable object'. That covers a loop-body local, the same local in a helper called twice, or even a different lambda type. ownerCount is incremented and the old pointer is returned, so the server invokes the first handler's copy with its stale captures. If those captures are references to objects that have since died, the stored copy reads dangling references (UB). callbacks.md promises reuse only for 'the same lvalue callable object'.

Failure scenario: `std::vector<mpcabi::RemoteCallbackGuard<Callback>> guards; for (int i = 0; i < 3; ++i) { auto h = [i](mpcabi::CallbackCall&, int v) noexcept { return v + i; }; guards.push_back(remote.registerCallbackWithGuard<Callback>("Callback", h)); }` Because h normally occupies the same stack slot each iteration, all three guards share one registration, and callRemote(10, guards[2].get()) runs the i==0 copy. The same happens with a helper `RemoteCallbackGuard<Callback> watch(Remote& r, Ctx* c) { auto h = [c](mpcabi::CallbackCall&, int v) noexcept { return c->on(v); }; return r.registerCallbackWithGuard<Callback>("Callback", h); }` called twice: the second context never receives its callbacks.

Suggested fix: Do not infer identity from the address of an object the library copies. Options: drop implicit reuse; make reuse explicit (a user-supplied key, or registration of a shared_ptr/reference_wrapper the library does not copy); or at least add the handler type to the key and document that the object must stay alive and unmodified while registered.

Verifier: confirmed (medium): I traced the path from the public API and could not refute it. No guard, generation counter or liveness check stops a different object at the same address from being treated as the same registration.

1. Entry point. `include/mpcabi/rpc/remote.hpp:266-268`: `registerCallbackWithGuard(name, THandler&&)` forwards to `registerCallback<TCallback>(name, std::forward<THandler>(handler))`. For a named lambda `h`, THandler is deduced as `L&` in both calls. `Rpc::Remote` is only an alias of `mpcabi::Remote` (`include/mpcabi/rpc.hpp:36`), so nothing changes the forwarding.

2. The key is a bare address. At `remote.hpp:316`, `callbackHandlerAddress<THandler>` returns `std::addressof(handler)` for any lvalue reference and nullptr otherwise (`remote.hpp:441-451`). `remote.hpp:481` stores that raw pointer in the registration.

3. Matching. `findReusableCallbackRegistration` (`remote.hpp:453-465`) checks only four things: `active`, `localTypeId`, `localHandlerAddress` and `ownerCount != nullptr`. `localTypeId` comes from `registry_.callbackTypeId<TCallback>()` (`remote.hpp:315`, the same id as `runtime.hpp:161`). That is the callback signature's id, not the handler type. Nothing checks liveness or generation.

4. On a match, `remote.hpp:321-326` runs `fetch_add(1)` and returns the existing `remotePointer`. `exportCallbackHandler` (`remote.hpp:329-330`) is skipped, so the new handler is never copied or registered.

5. The library owns a copy, so the user's object may die. `callback.hpp:404-4

Verifier: confirmed (high): I traced the full path. No guard, invariant or documented limitation stops it.

1. The identity key is only the address. include/mpcabi/rpc/remote.hpp:316 calls callbackHandlerAddress<THandler> (remote.hpp:440-451). Passing `h` deduces THandler = Lambda& in both registerCallbackWithGuard (266-270) and registerCallback (307), so the function returns std::addressof(handler). findReusableCallbackRegistration (remote.hpp:453-465) matches only on active, localTypeId and localHandlerAddress. localTypeId is the callback signature id, not the handler type. On a match, remote.hpp:321-326 calls fetch_add on ownerCount and returns the existing remotePointer. The new handler is never exported.

2. The library owns its own copy, so the caller's object can die right after registering. remote.hpp:329-330 calls runtime.hpp:159-166, which calls CallbackStore::exportHandler. At callback.hpp:408 that does `new HandlerType{std::forward<THandler>(handler)}`, with HandlerType = decay = Lambda. remote.hpp:481 keeps the caller's address indefinitely, and nothing invalidates it when the caller's object is destroyed.

3. The dispatch path really reaches the first copy. On the server, __mpcabi_materialize_callback binds a slot to descriptor.objectId (runtime.hpp:1135-1153). The stub CallbackStub::call calls invokeRemoteCallback(TSlot) (runtime.hpp:1556-1565). That reads binding.callbackObjectId into the message (runtime.hpp:318, 333). On the client, dispatchLocalCallback does acquireObject(objectId) an

## [confirmed] [high] Server accept loop busy-spins forever and run() never returns after Listener::requestStop(endpoint)
include/mpcabi/rpc/remote.hpp:795 (scope rpc-remote-server)

runAcceptLoop exits only when Server::stopped_ is true. Listener::accept(), however, returns false immediately, without waiting, whenever ListenerState::stopRequested is non-zero (listener.hpp:253-256). That flag lives in the listener's shared memory and is never cleared. It is set by the public static Listener::requestStop(endpoint) (listener.hpp:324), which architecture.md documents as the listener shutdown transition, and by any process that maps the listener. When something other than Server::requestStop() (which sets stopped_ first) sets it, `while (!stopped_) { if (listener_->accept(session) && ...) }` calls accept in a tight loop that keeps locking the process-shared listener mutex. stopSessions() is never reached, and Server::run(), documented as 'Waits until the server's background accept loop stops', never returns. Meanwhile new clients are rejected with 'listener is stopped'.

Failure scenario: The server process runs `Rpc::Server server{"svc", functions}; server.run(); return 0;`, the pattern in docs/remote-c-abi.md. A supervisor process, or a bound 'shutdown' function with no access to the Server object, calls `mpcabi::Listener::requestStop("svc")`. The accept thread then uses 100% of one core indefinitely, main stays blocked in run(), and the process never exits.

Suggested fix: Treat accept()==false as terminal in runAcceptLoop: break, or set stopped_ when the shared stopRequested flag is observed. Server::requestStop should also signal through the already-mapped listener_ instead of re-opening the listener by name.

Verifier: confirmed (medium): I traced the path on both platforms and found nothing that stops it.

1. **Public trigger.** `Listener::requestStop(const char*)` (include/mpcabi/rpc/listener.hpp:324-346) is a public static `noexcept` function, exported through `<mpcabi/rpc.hpp>` (rpc.hpp:15). It opens the listener by name with `os::SharedMemory::openExisting`, which works from any process in the same session or namespace, and also from the same process (Windows src/os/windows/shared_memory.cpp, OpenFileMappingA; POSIX src/os/posix/shared_memory.cpp, `shm_open` O_RDWR). It checks `magic == ListenerMagic`, which is true for a Server-owned listener. Under the mutex it stores `stopRequested = 1`, closes Requested and Creating slots, and calls `notifyAll` on `requestCondition` and `acceptedCondition`. docs/architecture.md:18 documents this call as the listener shutdown transition that "wakes ... the listener accept loop".

2. **The flag is never cleared.** It is set to 0 only in `initializeListenerState` (listener.hpp:202). No other code writes it. A recreated listener does not inherit it, because `createNew` is exclusive (CREATE + ERROR_ALREADY_EXISTS check on Windows, O_EXCL on POSIX).

3. **`accept()` returns false at once from then on.** In `accept()` (listener.hpp:239-259), `findRequestedSlotLocked()` finds nothing, because `requestStop` closed every pending slot and `ClientConnector::allocateSlot` now throws "listener is stopped" (listener.hpp:610-613), so no new Requested slot can appear. Line 253 then se

Verifier: confirmed (medium): I could not refute it. I traced the code and nothing stops the spin: no guard, no invariant, and no design rule.

1. The loop ignores the listener's stop state. In include/mpcabi/rpc/remote.hpp:795-802 the loop is `while (!stopped_) { AcceptedSession session{}; if (listener_->accept(session) && !startSession(session)) ... }`. When `accept()` returns false, the `&&` short-circuits and the loop simply runs again. The only place `stopped_` is set to true is `Server::requestStop()` (remote.hpp:725); grep finds no other. `run()` (remote.hpp:717-720) is `stopAcceptThread()`, which is just `acceptThread_.join()` (remote.hpp:778-784), so it returns only when this loop exits.

2. Once the listener is stopped, `accept()` returns false forever. In listener.hpp:244-258, `accept()` returns false without waiting when no slot is Requested and `stopRequested != 0`. `stopRequested` is reset only by `initializeListenerState` (listener.hpp:202). `Listener::requestStop` (listener.hpp:324-340) sets it to 1 and moves every Requested/Creating slot to Closed (listener.hpp:174-183). After that, `ClientConnector::allocateSlot` throws "listener is stopped" before it can allocate a slot (listener.hpp:610-612). So no slot can ever become Requested again, and every later `accept()` returns false immediately.

3. Each loop iteration is non-blocking, so the spin is hot:
   - Windows: every `accept()` call runs `CreateMutexA`, `CreateSemaphoreA`, `WaitForSingleObject`, `ReleaseMutex` and two `CloseHandle` ca

## [confirmed] [medium] A failed get<T>() leaves the global trampoline rebound with an orphan token: existing pointers are misrouted and later used after free
include/mpcabi/rpc/remote.hpp:96 (scope rpc-remote-server)

RemoteFunctionPointerSlot::bind updates generation_, activeToken_ and runtime_ (lines 96-98) before copyCheckedCString validates the name (line 99). The copy throws for nullptr or for names of 64 bytes or more; for a too-long name it has already overwritten the first 63 bytes of functionName_. Remote::get then propagates the exception without calling rememberResetter. The slot is left with an activeToken_ that no Remote owns. Pointers already returned for the same (TFunction, TSlot) now call the truncated name. When the owning Remote closes, unbind(oldToken) does nothing because the token changed, so runtime_ keeps pointing at the destroyed Runtime. A later call through the pointer dereferences freed memory instead of throwing 'remote function pointer is not bound', which is the behaviour the token mechanism is meant to guarantee. rememberResetter (lines 422-438) has the same gap when it throws 'too many remote function pointer bindings' after a successful bind. It also modifies resetters_ and resetterCount_ without a lock, so concurrent get() calls on one Remote can lose a resetter and leave the slot bound to a dead Runtime. Lazy function-local statics initialized on several threads are one way to get such concurrent calls.

Failure scenario: `Remote r = Rpc::connect(ep, mpcabi::UseTypes<>{}); auto add = r.get<Add>("add"); try { r.get<Add>(nullptr); } catch (const mpcabi::RpcError&) {} r.close(); add(1, 2);` close() calls unbind(t1), but activeToken_ is now t2, so runtime_ still points at the freed Runtime, and add() reads runtime->stackBytes() from freed memory. Before close, if the failed get used a 70-character name, add(1, 2) calls the 63-character truncation instead of "add".

Suggested fix: In bind, validate and copy the name into a local buffer first, and change the static state only after everything that can throw has succeeded. In Remote::get, reserve the resetter entry before binding, or unbind on failure. Protect resetters_ with a mutex.

Verifier: confirmed (medium): I traced the reported sequence through the code and it holds, reading only, with no build or run.

1. Early mutation. In include/mpcabi/rpc/remote.hpp:90-101, bind() takes mutex_, then sets generation_, activeToken_ = t2 and runtime_ = &runtime (lines 96-98) before copyCheckedCString runs (line 99).
2. Where the copy throws. In include/mpcabi/rpc/detail/fixed_string.hpp:20-23 it throws RpcError for a nullptr source before writing anything. At lines 25-34 it copies indexes 0..62, then throws for strlen >= 64. functionName_[0..62] is left as the new 63-character prefix and byte [63] is the old '\0'.
3. No rollback in get(). remote.hpp:244-245 calls bind() and then rememberResetter() with no try/catch. The resetter entry from the first get keeps t1, because the token is only updated on success (lines 424-430). The LockGuard in thread/local_mutex.hpp is RAII, so the lock is released while unwinding; it does not stop the bug.
4. close() no longer clears the slot. close() (remote.hpp:220-228) calls resetFunctionPointers() (lines 570-581), which calls unbind(t1). unbind returns early at lines 107-110 because activeToken_ is t2. runtime_.reset() at line 227 then destroys the Runtime.
5. Nothing else clears it. unbind is the only code that resets runtime_ or activeToken_ (checked by grep). ~Runtime (runtime.hpp:94-98) only calls requestStop() and releaseCurrentThreadState().
6. The call reads freed memory. invoke (remote.hpp:117-143) reads runtime_ as non-null, so it skips the intende

## [refuted] [medium] getManual() callables keep a raw Runtime* that is never invalidated, so calls after close() or destruction are use-after-free
include/mpcabi/rpc/manual_call.hpp:173 (scope rpc-remote-server)

Remote::getManual returns ManualRemoteFunction{*runtime_, ...} (remote.hpp:260), which stores `Runtime* runtime_` (manual_call.hpp:173 and 200). Nothing tracks or resets that pointer. Remote::close() resets only the get<T>() trampolines (resetFunctionPointers) and then destroys the Runtime. The `runtime_ == nullptr` check in operator() (line 182) can never fire. The same teardown that makes a get<T>() pointer throw RpcError therefore makes a getManual callable construct a ManualCall on a freed Runtime, which calls stackBytes(), callFunction and accesses the unmapped channel. manual-stack-calls.md recommends getManual 'when ownership of several remotes must be explicit', yet it is less safe than get<T>() after close.

Failure scenario: `auto countText = remote.getManual<ManualCountText>("countManualStackText", encoder); remote.close(); countText("x", 1);` ManualCall's constructor reads stackBytes() from the freed Runtime, then sends through a destroyed SharedChannel mapping. The same happens in a facade that stores getManual callables in globals and is shut down while another thread can still call them.

Suggested fix: Give ManualRemoteFunction a shared or weak handle to the Runtime (Remote can hold runtime_ as a shared_ptr), or register an invalidation token with the Remote as the trampolines do. Throw RpcError("remote is closed") when the Runtime is gone.

Verifier: refuted (none): The code path is real, but this is the caller using a borrowed handle after closing or destroying its owner. It is not a library defect, and nothing in the docs is contradicted.

1. The handle is borrowed by design. ManualRemoteFunction's only constructor takes `Runtime&` (include/mpcabi/rpc/manual_call.hpp:172). docs/README.md:14 says "Public contracts live in the installed headers". The client Runtime is freed only by the user's own actions on the Remote: close() (include/mpcabi/rpc/remote.hpp:220-229), the destructor (174-177) or move-assignment (198-216). No peer or transport event frees it; a grep of include/ finds no other `runtime_.reset` and no other close() call. So the bug cannot be triggered across the SECURITY.md trust boundary (SECURITY.md:17-27, which covers peer-originated data).

2. No doc promises that a getManual callable is safe after close. docs/manual-stack-calls.md:7 recommends getManual to avoid the process-global (TFunction, TSlot) trampoline collision ("ownership of several remotes must be explicit"). That sentence is about which Remote a call goes to, not about behaviour after close. Even get<T>() throwing after close is undocumented: tests/test_negative.cpp:87-98 only checks that `remote.get()` on a closed Remote throws.

3. The get<T>() reset exists because those trampolines are process-global statics shared across Remotes, with a token so that one owner closing does not clear another's binding (remote.hpp:73-151, 570-581; tests/test_rpc.cpp:873-89

## [confirmed] [medium] Server keeps references to caller-owned FunctionCollection/CallbackStubs, so temporaries dangle into every session
include/mpcabi/rpc/remote.hpp:750 (scope rpc-remote-server)

The public constructors take `const FunctionCollection&` and `const CallbackStubs&`. The private constructor stores collection_ as a reference and runtimeRegistry_ = &callbackStubs.registry() or &collection.registry() (lines 690-703, 750, 909-912). A const& binds to a temporary without any warning, and a stub set reads like a configuration value: StackBytes and QueueCapacity are passed as temporaries in the same call. Once the full-expression ends, the accept thread, already running, builds every ServerSessionThread/Runtime from *runtimeRegistry_ and dispatches through collection_, both of which are destroyed objects. In addition, calling bind() on the referenced collection after the Server has started modifies entries_ and count_ while session threads read them in find(), which is a data race. Nothing in the docs says the collection must stay alive or unchanged.

Failure scenario: `Rpc::Server server{"svc", functions, mpcabi::CallbackStubs{mpcabi::CallbackStubSet<OnText, 16U>{"OnText"}}};` or `Rpc::Server server{"svc", makeFunctions()};`, where makeFunctions returns a FunctionCollection by value. When the first client connects, the session Runtime and function dispatch read a dead stack temporary. This may appear to work, then dispatch wrongly or crash.

Suggested fix: Store copies in the Server: TypeRegistry is a copyable value type (Remote already copies it), and FunctionCollection can be copied too. Alternatively, add deleted rvalue overloads such as `Server(const char*, FunctionCollection&&, ...) = delete;` and document that the collection must not change after construction.

Verifier: confirmed (low): I traced the full path and found nothing that stops it.

1. Public entry points: `include/mpcabi/rpc/remote.hpp:690-703`. Both public `Server` constructors take `const FunctionCollection&` and `const CallbackStubs&`. They delegate with `collection.registry()` or `callbackStubs.registry()`, which are references to members of the caller's object.

2. What the server keeps: the private constructor at `remote.hpp:748-756` stores `collection_{collection}`, a reference member (`:909`), and `runtimeRegistry_{&runtimeRegistry}`, a raw pointer (`:912`). It then calls `startAcceptThread()` (`:755`), so the accept thread is running before the caller's full-expression ends.

3. How each session uses it: on every accept, `startSession` at `remote.hpp:822` builds `ServerSessionThread(session, collection_, *runtimeRegistry_)`.
   - `ServerSessionThread` stores `const FunctionCollection&` (`:620`, `:673`) and calls `runtime_->runServer(collection_)` (`:658`).
   - The `Runtime` stores only a pointer, `registry_{&registry}` (`runtime.hpp:83`), with no copy.
   - `runServer` sets `activeCollection_ = &collection` (`runtime.hpp:418`), then dispatches through `collection->dispatch` (`:441`, `:1086`).
   - That reaches `function_collection.hpp:89-92` and `:123-134`, which read `entries_` and `count_` and call `entry.dispatch`, a function pointer loaded from that memory.

4. Where the registry is read later:
   - `runtime.hpp:1139` and `:1149` (`__mpcabi_materialize_callback`)
   - `:275-300` (`im

## [confirmed] [medium] User callback handlers are destroyed while Runtime::callbacksMutex_ is held; a handler that owns a guard re-locks it and runs an RPC (self-deadlock on Linux)
include/mpcabi/rpc/remote.hpp:536 (scope rpc-remote-server)

Remote::releaseCallbackRegistration calls Runtime::unregisterCallbackObject (runtime.hpp:237-241). That function holds callbacksMutex_ while CallbackStore::releaseObject/destroyObject deletes the user's handler copy (callback.hpp:567-572). CallbackObjectInvocationScope does the same after a deferred release. Suppose the handler owns state that owns a RemoteCallbackGuard. Its destructor then calls Remote::unregisterCallback and releaseRemoteCallback, which runs an RPC with callbacksMutex_ held; the synchronization.md lock table says this mutex allows 'no transport waits'. The same thread then locks callbacksMutex_ again in popFrame (runtime.hpp:914) and in forgetMaterializedCallbackExport. On POSIX, LocalMutex is a non-recursive PTHREAD_PRIO_INHERIT mutex; relocking it by its owner makes glibc block forever. On Windows (recursive CRITICAL_SECTION) it works, but every other thread that needs callbacksMutex_, for example dispatchLocalCallback, blocks for the whole RPC. Because the Linux tests have not been run, this would not have been seen.

Failure scenario: `struct Ctx { mpcabi::RemoteCallbackGuard<Inner> inner; }; auto ctx = std::make_shared<Ctx>(); ctx->inner = remote.registerCallbackWithGuard<Inner>("Inner", hi); auto outer = remote.registerCallbackWithGuard<Outer>("Outer", [ctx](mpcabi::CallbackCall&, int v) noexcept { return v; }); ctx.reset(); outer.reset();` Destroying the outer handler copy, now the last owner of Ctx, under callbacksMutex_ resets `inner`. That sends __mpcabi_release_callback and then locks callbacksMutex_ again on the same thread, which hangs on Linux.

Suggested fix: In CallbackStore, take the handler pointer and destroy function out of the object while holding the lock, and call the destroy function only after callbacksMutex_ is released, in both the releaseObject and releaseObjectInvocation paths.

Verifier: confirmed (medium): I traced the path from the public RemoteCallbackGuard::reset()/destructor and could not refute any step.

1. include/mpcabi/rpc/remote.hpp:602-611: RemoteCallbackGuard::reset calls Remote::unregisterCallback (360-391). That function drops callbackRegistrationsMutex_ when its scope ends at 386, then calls releaseCallbackRegistration (389). releaseCallbackRegistration (522-538) runs the release RPC at 530 with no lock held, then calls runtime_->unregisterCallbackObject at 536.

2. runtime.hpp:237-241: unregisterCallbackObject holds callbacksMutex_ for the whole of callbacks_.releaseObject. The path continues through callback.hpp:431-449 releaseObject -> destroyObject (567-572) -> object.destroy(handler) -> destroyHandler (581-585). destroyHandler does `delete static_cast<THandler*>(handler)`, so the user's handler destructor runs inside the lock. The deferred path does the same: runtime.hpp:598-602 ~CallbackObjectInvocationScope takes the lock, then callback.hpp:455-469 releaseObjectInvocation -> destroyObject (464). This path is reached when a handler releases its own guard while it is being dispatched.

3. Nested release in the reported scenario: the outer lambda copy is the last owner of Ctx, so ~Ctx -> ~RemoteCallbackGuard<Inner> -> unregisterCallback. callbackRegistrationsMutex_ is free at that point. The Inner registration is still active with ownerCount 1, so fetch_sub returns 1 and the release goes ahead.
   - Runtime::releaseRemoteCallback (runtime.hpp:257-265) -> call

## [unverified] [low] Session closure depends on Runtime destruction, so runtime()/runtimeHandle() keep stopped sessions' channels open and clients hang
include/mpcabi/rpc/remote.hpp:742 (scope rpc-remote-server)

Server::runtime() appends a shared_ptr lease to runtimeReferenceLeases_ on every call and never prunes it before ~Server. Periodic calls therefore grow the vector without bound and keep alive every session Runtime they ever returned, about 9 MiB each including the server-owned channel. More importantly, serverClosed is published only in ~SharedChannel. When a session that has a lease, or a runtimeHandle() held by user code, is stopped, ~ServerSessionThread joins the worker but the Runtime survives. Stops come from Server::requestStop() or from a worker that exited on an exception. The still-connected client's next call is queued successfully and waitForReturn polls forever because peerClosed never becomes true. A ~Remote with registered callbacks hangs the same way in its release RPC. Without the extra reference the client would get TransportError. Even without leases, a worker that died on an exception is reaped, and its channel closed, only when another client connects.

Failure scenario: Server code calls `server.runtime()` once, for example to log stackBytes(). Later it calls `server.requestStop(); server.run();` and keeps doing cleanup while the Server object is still alive. A connected client that calls any function, or destroys a Remote with callbacks registered, blocks until the Server object is destroyed. With a user-held runtimeHandle(), as test ServerRuntimeHandleKeepsRuntimeAliveAfterSessionReap keeps one, it blocks until that handle is released.

Suggested fix: Publish channel closure (SharedChannel::close(Server)) when the session worker stops or exits, independently of the Runtime's lifetime. Deduplicate leases, or drop those of finished sessions. Consider deprecating the raw-reference accessor.

## [unverified] [low] TypeRegistry is modified by registerCallback without a lock while other threads read it
include/mpcabi/rpc/remote.hpp:314 (scope rpc-remote-server)

registerCallback calls registry_.registerCallbackType<TCallback>(name) before it takes callbackRegistrationsMutex_. On the first registration of a callback type, ensureCallbackType (traits.hpp:346-375) writes entries_[count_] and increments count_ without synchronization. The same registry is read concurrently by the client Runtime (registry_->callbackTypeId in exportCallbackHandler, importCallback and resolveCallbackSlot) and by other threads' registerCallback calls. The existence of callbackRegistrationsMutex_, and the remote-c-abi.md facade that registers inside every public call, imply that concurrent registration is expected.

Failure scenario: Two threads make the first registrations of two different callback types at the same moment, for example two facade entry points that each register per call. Both see findEntry()==nullptr and write the same entries_[count_]. count_ ends at k+2, and entry k can hold the typeKey of one type with the typeId of the other. Later calls then fail with 'callback descriptor has wrong type' or 'callback type is not registered', or materialize under the wrong wire name. Formally this is a data race (UB).

Suggested fix: Call registerCallbackType while holding callbackRegistrationsMutex_ and make the Runtime's readers synchronize with it. Alternatively, register callback types once when the Remote is constructed (for example through UseTypes) and keep the registry immutable afterwards.

## [confirmed] [critical] Callbacks are routed to the thread that registered them, so using a registered callback from any other client thread deadlocks
include/mpcabi/rpc/runtime.hpp:331 (scope rpc-serialization)

The `__mpcabi_materialize_callback` handler binds the server slot with `ownerThreadId = activeRequestSourceThreadId`, i.e. the client thread that called `registerCallback` (runtime.hpp:1143-1147, stored by `CallbackStore::bindSlot`, callback.hpp:484). When a later typed call passes that callback, `importCallback` finds the existing binding through `findSlotForObject` (runtime.hpp:286) and keeps its owner. `invokeRemoteCallback` then sets `destinationThreadId = binding.ownerThreadId` (runtime.hpp:331). On the client, `canDispatchWhileWaiting` rejects any CallbackCall whose destination is not the current logical thread (runtime.hpp:467-471), so the thread actually blocked in that conversation parks the message. The registering thread never dispatches it either: it is in a different conversation or not in an RPC at all. Logical thread ids are unique per OS thread by default (src/thread/context.cpp). No doc mentions this thread affinity, and every callback test registers and invokes on the same thread.

Failure scenario: The client's main thread runs `vector_math::initialize()`, which registers `gOnRangeGuard` via `registerCallbackWithGuard` (examples/vector_math/vector_math_remote.cpp:153). A worker thread later calls `vector_math::visit_ranges_until(file, n, onRange)`. The server's `visit_ranges_until` calls the stub, and the CallbackCall carries destinationThreadId = main thread. The worker's `waitForReturn` parks it and spins on 1 ms sleeps, while the server session thread waits forever for the callback return. Both sides hang; the only escape is 16 unrelated messages overflowing the pending buffer.

Suggested fix: Route a CallbackCall to the thread blocked in the current conversation. In `invokeRemoteCallback`, take the destination from the source thread of the request being dispatched (`threadState().activeRequestSourceThreadId`) rather than the registration-time owner. Alternatively, let `canDispatchWhileWaiting` accept a CallbackCall whose conversation and ancestry match regardless of `destinationThreadId`. Add a test that registers on one thread and invokes from another.

Verifier: confirmed (high): I traced the full path from the public API and could not find anything that refutes it. Every guard on the way either lets the message through or is the cause of the hang.

1. Registration on thread M. `Remote::registerCallback` (include/mpcabi/rpc/remote.hpp:307-356) calls `Runtime::materializeRemoteCallback` (runtime.hpp:245-254), which calls `callFunction`. That stamps `sourceThreadId` with M's logical id (runtime.hpp:360).
2. Server side of the registration. `dispatchRequestBody` installs `RequestSourceThreadScope` with that source id (runtime.hpp:1047). `dispatchInternalFunction` then binds the slot with `ownerThreadId = activeRequestSourceThreadId`, which is M (runtime.hpp:1143-1147; stored at callback.hpp:484). This binding is persistent: it is not leased to a frame, and only `__mpcabi_release_callback` removes it (runtime.hpp:1156-1163).
3. Later call from thread W. The `get<>` trampoline (remote.hpp:117-144) runs `writeArgument` -> `CallWriter::writeCallback` -> `exportCallback`. `findRegisteredCallbackDescriptor` (runtime.hpp:771-791) returns the same descriptor and does not check the thread; the vector_math local/remote pair lookup is at lines 782-788. `callFunction` on W opens a new conversation C_W with `sourceThreadId` = W (runtime.hpp:349-361).
4. Server dispatch of W's call. `readArgument<OnRange>` -> `readCallback` -> `importCallback`. `findSlotForObject` (runtime.hpp:286; callback.hpp:505-517) finds the persistent binding, so the branch that would bind with 

Verifier: confirmed (high): I couldn't refute this one. I traced the code path and nothing (no guard, no documented design choice, no language or OS behaviour) stops the deadlock.

Step by step, with logical thread ids C1 (registers the callback) and C2 (makes the call):
1. C1 calls `registerCallback`/`registerCallbackWithGuard` (remote.hpp:307-339). This runs `materializeRemoteCallback` → `callFunction("__mpcabi_materialize_callback")`, and `callFunction` stamps `sourceThreadId = currentThreadContext().logicalThreadId()`, i.e. C1 (runtime.hpp:360).
2. On the server, `dispatchRequestBody` sets `activeRequestSourceThreadId = message.header.sourceThreadId` (runtime.hpp:1047). The materialize handler then calls `bindSlot` with `ownerThreadId = C1` (runtime.hpp:1143-1147, stored at callback.hpp:484). This binding is not leased to a frame, so it outlives the call and is freed only by `__mpcabi_release_callback`.
3. C2 makes a typed call that passes the callback. `writeCallback` → `exportCallback` → `findRegisteredCallbackDescriptor` returns the same descriptor (runtime.hpp:771-791). C2's `callFunction` opens a new conversation CV2 with frame F2 (runtime.hpp:349-352) and waits.
4. The server's `importCallback` finds the existing binding through `findSlotForObject`. That lookup matches only on typeId and objectId, ignoring conversation and thread (callback.hpp:505-517). The owner is not updated (runtime.hpp:286-294).
5. When the server code calls the stub, `invokeRemoteCallback` uses the current conversation C

## [confirmed] [high] ManualCall::push(value) / CallWriter::push(value) put the value in the sequential argument area and shift every wire argument
include/mpcabi/rpc/stack.hpp:247 (scope rpc-serialization)

`pushObjectAddress` uses `pushObject`, which allocates from the low end (`allocate()` from `top_`). The low end is exactly the region `CallReader` reads sequentially from offset 0 (stack.hpp:693, 703-706). `ManualCall::invoke` serializes the wire arguments after the encoder's pushes (manual_call.hpp:125), so a pushed single value occupies offset 0 and the receiver reads its bytes as the first wire argument. The array forms (`push(ptr, n)`, `pushUninitialized`, `pushContainer`, `pushRange`) allocate from the high end and work. The single-value form is documented in docs/manual-stack-calls.md (`call.push(value); // one trivially-copyable value`) as returning an address to pass to `invoke`, but no test or example uses it; all of them use the array overload.

Failure scenario: The server binds `int readOne(mpcabi::RemoteStackAddress<int> a) { return *mpcabi::currentStackPointer(a); }` and the client encoder does `auto a = call.push(42); return call.invoke(a);`. The low area becomes [42|pad][a.offset][a.count], so the server reads RemoteStackAddress{offset=42, count=0}. That offset is in the gap, and the call fails with "stack access outside used extents". With a signature such as `f(int x, RemoteStackAddress<Foo>)`, `x` instead silently receives the first bytes of Foo.

Suggested fix: Allocate single pushed values from the data (high) region: implement `pushObjectAddress` and `CallWriter::push(const T&)` as `pushArrayAddress(&value, 1U)`. Add an RPC test for `call.push(value)` followed by `invoke`.

Verifier: confirmed (medium): Traced from the public entry point to the failure on the server; no guard stops it.

Client side, x64, default stack of 8192 bytes:
- ManualCall's constructor starts with top_=0 and bottom_=8192 (include/mpcabi/rpc/manual_call.hpp:43-44, include/mpcabi/rpc/stack.hpp:116-124).
- call.push(42) runs ManualCall::push (manual_call.hpp:55-58), then CallWriter::push (stack.hpp:542-545), then pushObjectAddress (stack.hpp:245-249), then pushObject (stack.hpp:233-241), then allocate() (stack.hpp:421-430). allocate() is the low-end allocator: the value goes to offset 0, top_ becomes 4, and the call returns {offset 0, count 1}.
- call.invoke(a) runs writeArgument (manual_call.hpp:125) only after the encoder's pushes. RemoteStackAddress has no IpcTypeTraits specialization (the only ones are at traits.hpp:47/55 and in user code), so its Kind is Value. traits.hpp:462-465 then calls CallWriter::write (stack.hpp:528-531), which also uses pushObject and allocate(16, 8): the address lands at offset 8 and top_ becomes 24.
- The low bytes are now: [0..3]=42, [4..7]=0 (Storage is zero-initialized, stack.hpp:483-486), [8..15]=0 (a.offset), [16..23]=1 (a.count).
- copyStackToMessage (runtime.hpp:1372-1388) sends top=24 and bottom=8192.

Server side:
- copyMessageToStack (runtime.hpp:1391-1415) rebuilds the same layout, and ArgumentStackScope installs it (runtime.hpp:1046).
- FunctionCollection::dispatchFunction creates CallReader with cursor 0 (function_collection.hpp:144, stack.hpp:693).
- readArgu

Verifier: confirmed (medium): I could not refute it. No guard, invariant or design rule applies, and C++ overload rules send `call.push(42)` to the faulty single-value path.

**Write path (client)**
- One argument means only the single-value overload can match: include/mpcabi/rpc/manual_call.hpp:55-58 `push(const TType&)` calls `writer_.push(value)`. The `(ptr, count)` overload at :62 needs two arguments.
- include/mpcabi/rpc/stack.hpp:541-545 `CallWriter::push(const T&)` calls `stack_.pushObjectAddress`. That calls `pushObject` (:244-249, :233-241), which calls `allocate()` (:421-430). `allocate()` grows `top_`, the low end.
- Every array form grows `bottom_`, the high end: `push(ptr,n)` (:548-552) calls `pushArrayAddress` (:282-286), then `pushArray` / `pushUninitializedArray` (:271-278), then `allocateArray` (:433-447). `pushUninitialized` (:556-560) and `pushRange` (:587) also use `pushUninitializedArray`.
- `invoke` (manual_call.hpp:125) writes each wire argument through `writeArgument`. traits.hpp:462-465 sends `TransferKind::Value` to `writer.write`, which calls `pushObject` (stack.hpp:528-531), also at the low end. A grep finds no `IpcTypeTraits<RemoteStackAddress>` specialization, so the address is a Value. It therefore lands after the pushed value in the same sequential area.

**Wire and read path (server)**
- `copyStackToMessage` (runtime.hpp:364-365, :1372-1388) sends only `topBytes` and `bottomOffset`. No argument-start offset exists.
- The server rebuilds the identical layout: runtime.hpp:10

## [refuted] [high] resolveNullTerminated returns the raw peer-supplied pointer when no copy is attached, and the documented callback pattern dereferences it
include/mpcabi/rpc/callback.hpp:124 (scope rpc-serialization)

When no `CallbackPointerCopy` matches, `tryResolveNullTerminated` returns `text` unchanged (callback.hpp:119-124), and `resolveNullTerminated` throws only when the result is null. The pointer value comes straight from the peer's argument stack, and the peer also controls `callbackPointerCopyCount`, including setting it to 0. SECURITY.md and synchronization.md document this raw fallback only for `resolveBuffer`. callbacks.md says `resolveNullTerminated` "throws on invalid stack metadata", yet its example (callbacks.md:22), examples/readme/peer.cpp:243 and the tests all hand `call.resolveNullTerminated(text)` straight to puts/strcmp.

Failure scenario: A misbehaving server already knows the client OnText handler's type id and object id from the descriptor it received. It sends a CallbackCall for that handler with callbackPointerCopyCount = 0 and an argument stack holding an arbitrary `const char*` such as 0x00007ffdeadbeef0. The client handler runs `std::puts(call.resolveNullTerminated(text))` and reads arbitrary client memory. The client crashes, or leaks memory contents back through the handler's return value (for example a strlen or checksum).

Suggested fix: Make the C-string resolvers copy-only: fail (nullptr or throw) when no attached copy exists, as `copyNullTerminatedFromRemote` already does. Alternatively, give the fallback variant an explicit name, document it like `resolveBuffer`, and switch the docs and examples to `copyNullTerminatedFromRemote`.

Verifier: refuted (none): The mechanics are accurate, and I traced them end to end. The code is header-only, so it is the same on Windows and Linux.

**How the forged call gets through**
- A `const char*` argument uses the default `TransferKind::Value` (include/mpcabi/rpc/traits.hpp:37-43) and is read as raw bytes (traits.hpp:485-487). The handler sees the peer's pointer bits.
- The server learns the callback descriptor from `__mpcabi_materialize_callback` (include/mpcabi/rpc/runtime.hpp:245-254, 1135-1153). Object ids are sequential from 1 anyway (include/mpcabi/rpc/callback.hpp:391, 407, 414).
- The `canDispatchWhileWaiting` gate (runtime.hpp:456-477) needs the conversation, frame and thread ids. The server already has all three from the request header (runtime.hpp:355-361).
- `copyMessageToStack` (runtime.hpp:1391-1415) accepts an 8-byte top extent.
- `validateCallbackPointerCopyCount` only rejects counts above 8 (runtime.hpp:1117-1123), so a count of 0 passes.
- With no copies, `findCopy` finds nothing (callback.hpp:250-261) and `tryResolveNullTerminated` returns `text` (callback.hpp:124). Nothing else stops it.

**Why it is not a defect**
1. **The docs say raw pointers are not validated.** SECURITY.md:20 says "Raw pointer values are not validated merely by crossing the RPC boundary", and SECURITY.md:3 says the transport "is not an authentication or sandbox boundary by itself". `text` is exactly such a raw pointer value.
2. **Copy-only semantics are deliberately a separate API family.** callbacks.

Verifier: refuted (none): I traced the reported path and it is mechanically reachable. A peer can send a CallbackCall with callbackPointerCopyCount = 0. That passes validateCallbackPointerCopyCount (include/mpcabi/rpc/runtime.hpp:1111-1123), findCopy finds nothing, and tryResolveNullTerminated returns `text` (include/mpcabi/rpc/callback.hpp:119-124). Even so, the behaviour is an explicit design decision, not a defect, for four reasons.

1) The fallback is the intended `resolve*` semantics, and the library provides a strict counterpart. tryResolveNullTerminated/resolveNullTerminated (callback.hpp:110-141) is written the same way as tryResolveBuffer/resolveBuffer (callback.hpp:207-247), whose raw fallback is documented as intentional (callback.hpp:233-238, docs/callbacks.md:72, docs/synchronization.md:154, SECURITY.md:20-22). The strict string variant exists: tryCopyNullTerminatedFromRemote/copyNullTerminatedFromRemote (callback.hpp:143-173). docs/callbacks.md:73-74 describes the copy* helpers as "remote-copy-only access" that "require an attached remote copy", so by contrast resolveNullTerminated is not copy-only. The repo's own malformed-wire test uses the strict variant (tests/test_rpc.cpp:899-903). The multiprocess test checks isRemoteCopyAvailable before resolveNullTerminated (tests/multiprocess_peer.cpp:528-532).

2) The code does not contradict its docs. docs/callbacks.md:71 says resolveNullTerminated "throws on invalid stack metadata", and it does. When a copy matches but its offset or size is b

## [confirmed] [high] Callback stubs strlen and copy every char* argument, over-reading binary or output buffers and failing on large shared-heap strings
include/mpcabi/rpc/runtime.hpp:1363 (scope rpc-serialization)

`recordCallbackCStringCopy` treats any `char*`/`const char*` callback argument as a NUL-terminated string: it runs `std::strlen(argument)` and then `arguments.pushArray(argument, len+1)` (runtime.hpp:1351-1367). This breaks in three ways:
- A `char*` holding binary data or an uninitialized output buffer is over-read by strlen (UB in the callback-calling process), and the copy is cut at the first zero byte. `copyBufferFromRemote` and `resolveBuffer` then refuse the real length.
- A string longer than the free stack space throws StackError. The stub swallows it and returns the policy default (runtime.hpp:1567-1577), so the callback is never delivered. This contradicts payload-transfer.md ("Large strings ... allocated from the shared heap and passed as ordinary char*") and callbacks.md ("Shared-heap pointers remain raw pointers").
- Writes the owner makes into the copy are never returned to the caller.

Failure scenario: (a) A curl-style write callback `size_t (*)(char* ptr, size_t size, size_t nmemb, void* user)` is invoked with a 4 KiB binary chunk that contains no zero byte: strlen runs past the end of the server's buffer, and the client cannot retrieve `size*nmemb` bytes. (b) A `void (*)(const char*)` callback is invoked with a 100 KiB string from the shared heap: `pushArray` throws "stack size multiplication overflow", the client is never called, and the server only gets a default return.

Suggested fix: Stop inferring C-string semantics from the `char*` type. Attach copies only through an explicit opt-in (a CString wrapper type or an IpcTypeTraits hook), and skip pointers that lie in a registered shared heap. Bound the scan with strnlen against the remaining stack space, and report overflow as a call failure rather than a silent default.

Verifier: confirmed (medium): Path (same header-only code on Windows and Linux): the materialized pointer is `&CallbackStub<T,Slot>::call` (callback.hpp:331). `CallbackStub::call` (runtime.hpp:1555-1565) calls `Runtime::invokeRemoteCallback` (runtime.hpp:313-342). That function builds a `SharedStack arguments{stackBytes_}` (319) and, for each argument, calls `writeCallbackInvocationArgument` (322-323, 1338-1344), which calls `recordCallbackCStringCopy` (1347-1369).

`recordCallbackCStringCopy` selects any argument whose type is `char*` or `const char*` purely by type (1351-1353). It runs `std::strlen(argument)` with no bound (1363), then `arguments.pushArray(argument, bytes)` (1364). Nothing guards this step:
- no bounded scan;
- no shared-heap check;
- no opt-out. It ignores `IpcTypeTraits`: `char*` defaults to `TransferKind::Value` (traits.hpp:38-43, 459-465), and even a user Custom trait for `const char*` would not stop the strlen and copy. No wrapper or trait exists (grep of include/ found none).

(1) Over-read is real. If the server calls the stub with a `char*` that has no NUL inside its bounds (a curl-style `char* ptr, size, nmemb` chunk, an expat- or http_parser-style `const char* s, len`, or an uninitialized output buffer), strlen reads past the object. That is undefined behaviour and can crash at a page boundary. The bytes it over-reads, up to the free stack space, are copied (stack.hpp:253-267) and sent to the peer (runtime.hpp:334-337).
- If the data has a zero byte at index k < len, the copy 

Verifier: confirmed (medium): How it works (include/mpcabi/rpc/runtime.hpp):
- Every argument of a materialized callback stub goes through writeCallbackInvocationArgument (runtime.hpp:323 -> 1338-1344). That function first serializes the raw pointer value with writeArgument and then always calls recordCallbackCStringCopy. Nothing can switch this off: a custom IpcTypeTraits<char*> only changes the writeArgument step, and Remote::registerCallback (remote.hpp:307-356) has no option for it.
- The copy is chosen by type alone: any char* or const char* argument (runtime.hpp:1350-1353). It does not check whether the pointer lies in a registered shared heap.
- runtime.hpp:1363 calls std::strlen(argument) with no limit. strlen requires a NUL-terminated string; otherwise the behaviour is undefined (C17 7.24.6.3, which C++17 includes via <cstring>). runtime.hpp:1364 then copies strlen+1 bytes into the call stack with pushArray. No guard: only a null check (1355) and a copy-count check (1359).

Failure (b): large strings, including shared-heap strings, are dropped. Fully reproduced:
- The call stack is SharedStack{stackBytes_} (runtime.hpp:319). Its size is 8192 by default (limits.hpp:20, remote.hpp:691/699) and at most 65536 (limits.hpp:17, validation.hpp:23-25).
- For a 100 KiB string, checkedMultiply(1, 102401) throws StackError "stack size multiplication overflow" (stack.hpp:411-418). With the default stack, anything above about 8 KB already throws "stack overflow" in allocateArray (stack.hpp:433-447).
- The exce

## [disputed] [high] Stub pointers are process-global, but slot bindings are per session and chosen through thread-local Runtime::current(), so a stored callback can reach the wrong client
include/mpcabi/rpc/runtime.hpp:1560 (scope rpc-serialization)

`CallbackStub<T, I>::call` is a single static function per (signature, slot). All session Runtimes of a Server share one stub registry (remote.hpp:621-622), but each Runtime has its own CallbackStore. Slot 0 of a signature can therefore be bound once in every session, and every client receives the same function-pointer value. The stub selects the binding through `Runtime::current()`, the thread-local runtime of whichever session thread happens to be running (runtime.hpp:1560-1565). A pointer the server keeps and later calls while serving another client runs that other client's binding for the same slot index. Called from a non-session thread, it silently returns the failure default. callbacks.md says the stub count bounds materialized pointers "in one process" and calls the pointer "meaningful in the connected server process", which implies the pointer value identifies a single callback in the process.

Failure scenario: Clients A and B each call `registerCallback<OnText>("OnText", ...)`, and both receive `&CallbackStub<OnText,0>::call`. A calls `subscribe(cbA)`, and the server stores the pointer in a global list. B calls `publish("x")`, and the server invokes the stored pointer on B's session thread. `Runtime::current()` is B's runtime, so B's slot-0 handler receives A's event. If B has nothing bound at slot 0, the call quietly returns 0.

Suggested fix: Allocate stub slots from one process-wide table that records the owning Runtime for each slot, and dispatch through that table instead of `Runtime::current()`. Otherwise, document that materialized pointers are valid only on their session's dispatch thread during a call, and detect cross-session use.

Verifier: confirmed (medium): I traced the path through the public API and checked every guard on the way. None of them stops the misrouting.

1. The stub addresses are shared by the whole process. `CallbackStubSet::registerInto` writes `&CallbackStub<T,I>::call` into one TypeRegistry (include/mpcabi/rpc/callback.hpp:320-332). `Server::startSession` gives that same registry to every session (include/mpcabi/rpc/remote.hpp:822). `ServerSessionThread` builds each session Runtime from it (remote.hpp:618-622).

2. The slot bindings belong to each session. Every Runtime has its own `CallbackStore callbacks_` (include/mpcabi/rpc/runtime.hpp:1433). In `__mpcabi_materialize_callback` (runtime.hpp:1135-1153), `bindSlot` searches only this store's bindings for the first free index (callback.hpp:471-491). It then returns `registry_->callbackSlotById(typeId, slotIndex)`. So the first registration in session A gets `&CallbackStub<T,0>::call`, and so does the first registration in session B: one pointer value for two different callbacks.

3. The server function receives that shared value. When client A passes the pointer, `exportCallback` turns it back into A's descriptor (runtime.hpp:170-183, 771-791). On the server, `importCallback` finds A's existing binding with `findSlotForObject` and returns `registry_->callbackSlot<T>(0)` (runtime.hpp:286-300). The server cannot tell A's pointer from B's.

4. Calling the stub picks the binding of whichever session thread is running. `CallbackStub::call` uses `Runtime::current()` 

Verifier: refuted (none): The code works the way the finding describes, but the failing scenario relies on a server use that the documented callback model cannot support, whatever routing scheme is used. What actually happens is a consequence of a deliberate design choice, not an implementation bug.

What I confirmed in the code:
- Each stub is one static function per (signature, slot): callback.hpp:293-307 and 327-332.
- All sessions share one stub registry: remote.hpp:618-622 and 822.
- Each session Runtime has its own CallbackStore: runtime.hpp:1432-1433.
- Materializing a callback binds the lowest free slot in that session's store only, so clients A and B can both get slot 0 and the same pointer value: runtime.hpp:1139-1153, callback.hpp:471-491.
- The stub picks its runtime with the thread-local Runtime::current(): runtime.hpp:1556-1566.

Why this is not a defect:
1. **A client can only receive a callback while it is blocked in its own call.** The client Remote owns no thread (remote.hpp:156-171). It reads incoming messages only inside waitForReturn (runtime.hpp:340, 370, 959-1000). It runs a CallbackCall only if the destination thread, the conversation id and the frame ancestry all match the call it is waiting on (runtime.hpp:456-477). architecture.md:22 and synchronization.md:102 state the same rule. A server therefore can never deliver A's callback while serving B, under any routing.
2. **The suggested fix would not make the scenario work either.** If the stub routed to A's runtime from B's se

## [confirmed] [medium] No helper checks NUL termination of peer-supplied strings; with StackBytes == MaxStackBytes, string scans run past the 64 KiB heap block
include/mpcabi/rpc/callback.hpp:154 (scope rpc-serialization)

`copyNullTerminatedFromRemote`, `tryCopyNullTerminatedFromRemote` and the copy branch of `resolveNullTerminated` only range-check [stackOffset, stackOffset+byteCount) (callback.hpp:122, 154, 263-267). They never require byteCount > 0 or a '\0' inside the range. `currentStackPointer<char>` checks only `count` bytes, yet docs/manual-stack-calls.md:26 and examples/vector_math/server.cpp:34 pass its result to C-string consumers. `SharedStack::Storage` is exactly MaxStackBytes with no trailing slack (stack.hpp:483-486). `checkRange` also accepts a zero-length range at offset == capacity, which yields a pointer one past the end of the array when capacity is the allowed maximum of 65536. With a smaller capacity, the zeroed tail of the storage stops the scan.

Failure scenario: The server is configured with StackBytes{65536}. A peer sends a CallbackPointerCopy {remoteAddress = the arg's pointer value, stackOffset = 65536, byteCount = 0}, or a `RemoteStackAddress<char>{65536, 0}` to a function that does `puts(currentStackPointer(text))`. The resolver returns storage+65536, and strlen/puts immediately read beyond the heap allocation. A non-terminated string ending at offset 65535 does the same.

Suggested fix: In the C-string resolvers, require byteCount >= 1 and a '\0' within the copy (memchr). Provide a checked `currentCString(RemoteStackAddress<char>)` helper. Allocate Storage with at least one guard zero byte beyond MaxStackBytes.

Verifier: confirmed (low): I could not refute the core claim. I traced the path from a peer-written WireMessage to the defect and checked every guard on the way.

1. Only the copy count is validated. runtime.hpp:1111-1123 (validateCallbackPointerCopyCount) checks callbackPointerCopyCount, and the CallbackCall constructor clamps it (callback.hpp:75). Nothing checks stackOffset or byteCount, and nothing looks for a NUL.

2. The peer controls which copy is used. findCopy (callback.hpp:250-261) matches on remoteAddress. Both remoteAddress and the pointer argument come from the peer: `const char*` uses the default Value trait, so it is a plain reader.read (traits.hpp:485-487).

3. The C-string helpers only range-check. tryCopyNullTerminatedFromRemote (callback.hpp:154), copyNullTerminatedFromRemote (165-173) and the copy branch of resolveNullTerminated (122) call copiedPointer (263-267). That calls SharedStack::pointer, then unsafePointer (stack.hpp:346-354), which does checkRange plus an alignment check of 1. checkRange (stack.hpp:459-472) accepts offset == capacity_ with size 0: `offset > capacity_` is false, `0 > 0` is false, and highRange is true because bottom_ <= capacity_. No byteCount >= 1 or memchr check exists anywhere in include/ (grep for memchr and strnlen finds nothing).

4. There is no terminator after the buffer. Storage is exactly `std::array<unsigned char, MaxStackBytes>` with alignas(64), so sizeof is 65536 and there is no slack (stack.hpp:483-486).

5. The 65536 configuration is allowed.

## [confirmed] [medium] Callback invocations ignore copy-back records, so output buffers in callback arguments are silently lost
include/mpcabi/rpc/runtime.hpp:341 (scope rpc-serialization)

`invokeRemoteCallback` serializes arguments through a CallWriter, so custom adapters can call `copyBackOnReturn` exactly as they do for function calls. After `waitForReturn`, however, it only calls `decodeReturnValue` (runtime.hpp:339-341) and never `performReturnedArgumentCopyBacks`, which `callFunction` does call (runtime.hpp:371). The callback owner does send back its modified argument stack: `dispatchRequestBody` fills `returnedArgumentStack` for every request (runtime.hpp:1050-1051). The same IpcTypeTraits that work for function calls (the IntBuffer trait in tests/test_rpc.cpp, `edge_label` in docs/remote-c-abi.md) therefore drop their output when the type is a callback parameter.

Failure scenario: A callback type `int (*)(IntBuffer out)` uses the test's IntBuffer trait (pushArray + copyBackOnReturn). The server calls `cb(IntBuffer{buf, 3})`, and the client handler writes 1,2,3 into its stack copy. The server's `buf` keeps its old contents, and no error is reported.

Suggested fix: In `invokeRemoteCallback`, call `performReturnedArgumentCopyBacks(*response, writer)` before `decodeReturnValue`; it already throws on a Failure response. Add a callback test that uses a copy-back trait.

Verifier: confirmed (medium): Traced from the public API, on both sides of the call.

Calling side (the server code that calls the callback stub):
- The only caller of `invokeRemoteCallback` is `CallbackStub<...>::call` (include/mpcabi/rpc/runtime.hpp:1556-1631). Stubs are registered through `CallbackStubSet`, which can be built from any function-pointer type (include/mpcabi/rpc/callback.hpp:310-335).
- `invokeRemoteCallback` builds a `CallWriter` and serializes each argument with `writeArgument` (runtime.hpp:319-323, 1338-1344). For a `TransferKind::Custom` type this runs `Adapter::writeArgument` (include/mpcabi/rpc/traits.hpp:466-469).
- If the adapter calls `copyBackOnReturn`, the record is stored in `copyBacks_` with no error (include/mpcabi/rpc/stack.hpp:607-624).
- After `waitForReturn`, the function only returns `decodeReturnValue<ReturnType>(*response)` (runtime.hpp:339-341). The writer goes out of scope with its records unused.
- `CallWriter::performCopyBacks` (stack.hpp:649-656) has one caller, `performReturnedArgumentCopyBacks` (runtime.hpp:385-393). That function also has one caller, `callFunction` (runtime.hpp:371).
- Both function-call paths use `callFunction` with the writer: the typed trampoline (include/mpcabi/rpc/remote.hpp:132-143) and `ManualCall::invoke` (include/mpcabi/rpc/manual_call.hpp:125-136). The callback path never does.

Owner side (the process that registered the handler) does send the modified bytes back:
- `dispatchRequestBody` copies the argument stack into `response.retu

## [confirmed] [medium] ManualRemoteFunction keeps a raw Runtime* that is never unbound, so a call after Remote::close() is a use-after-free
include/mpcabi/rpc/manual_call.hpp:186 (scope rpc-serialization)

`Remote::getManual` builds `ManualRemoteFunction{*runtime_, ...}`, which stores a raw `Runtime* runtime_` (manual_call.hpp:173, 200). `Remote::close()` and `~Remote` destroy that Runtime (`runtime_.reset()`, remote.hpp:227), but nothing clears the stored pointer. The `runtime_ == nullptr` guard and its "manual remote function is not bound" error (manual_call.hpp:182-185) can therefore never fire. By contrast, the trampolines from `Remote::get<T>()` are unbound by resetters on close and throw RpcError.

Failure scenario: `auto print = remote->getManual<Print>("print", enc); remote.reset(); print("x");`. The ManualCall constructor calls `runtime.stackBytes()` and `invoke()` calls `callFunction` on the freed Runtime: a heap use-after-free instead of an RpcError. This is plausible in facades that keep getManual objects in globals next to a `unique_ptr<Remote>` and tear them down out of order.

Suggested fix: Bind ManualRemoteFunction to a liveness token owned by the Remote, for example a `shared_ptr` to a lock-protected `Runtime*` that `close()` clears. Alternatively, register a resetter the way `get<T>()` does.

Verifier: confirmed (low): I traced the code path. Every factual claim in the report holds, and nothing in the code or docs refutes it. It is real, but I rate it low, not medium.

How the pointer is set:
- include/mpcabi/rpc/manual_call.hpp:172-173: the only constructor stores `runtime_{&runtime}` taken from a `Runtime&`, so the pointer is never null.
- The class has no default constructor and no reset or unbind member.
- So the guard at manual_call.hpp:182-185 (`throw RpcError{"manual remote function is not bound"}`) can never fire.

What a call does after close:
- manual_call.hpp:186 builds `ManualCall{*runtime_, ...}`.
- The ManualCall constructor at :42-43 reads `runtime.stackBytes()`.
- `invoke` at :122 installs the dangling pointer as the thread's current runtime.
- :128/:134 then call `callFunction` on the destroyed object.

Why nothing clears it:
- include/mpcabi/rpc/remote.hpp:251-262: `getManual` returns the object by value and registers nothing.
- By contrast, `get<T>()` registers a resetter at :244-245.
- `close()` at :220-229 runs `resetFunctionPointers()`, which only covers `get<T>()` slots, then `runtime_.reset()`.
- `runtime_` is a `unique_ptr<Runtime>` (:587), so this destroys the Runtime (runtime.hpp:94-98). Nothing keeps it alive.

Reachable from:
- `close()` while the Remote object is still alive.
- `~Remote`.
- Move-assignment, which calls `close()` first (remote.hpp:198-202). This covers a reconnect such as `remote = Rpc::connect(...)`.

Why it is a real gap and not just a danglin

## [confirmed] [medium] Stub registration assumes registry slot index == CallbackStub TSlot; duplicate or combined stub sets silently invoke the wrong callback
include/mpcabi/rpc/callback.hpp:331 (scope rpc-serialization)

`CallbackStubSet::registerSlots` appends `&CallbackStub<T, I>::call` for I = 0..Count-1 at registry index `entry.slotCount` (traits.hpp:340). Each stub, however, always resolves the binding for its compile-time `TSlot` (runtime.hpp:1565). Nothing checks that the two indices match, and duplicate function bytes are not rejected. If a signature already has slots, registry index k ends up holding the stub for slot k-N. This happens with two `CallbackStubSet<T, N>` entries in one CallbackStubs (for example merged per-module lists) or after a manual `registerCallbackSlot`. `bindSlot` then hands out index k, and calling that pointer dispatches the binding of slot k-N.

Failure scenario: `CallbackStubs stubs{CallbackStubSet<OnText,4>{"OnText"}, CallbackStubSet<OnText,4>{"OnText"}};` registers 8 slots without error, and indices 4..7 hold the stubs for slots 0..3. When a fifth callback is registered it is bound at index 4 but receives `&CallbackStub<OnText,0>::call`. Every invocation of it runs callback #1's handler with #5's arguments.

Suggested fix: In `registerInto`/`registerSlots`, require that `entry.slotCount == TIndexes` before each insert (or that the type has no slots yet), and reject function bytes that are already registered. Alternatively, store each stub's TSlot explicitly and bind by that value.

Verifier: confirmed (low): I traced the reported scenario end to end. Nothing in the code stops it.

Registration (`CallbackStubs stubs{CallbackStubSet<OnText,4>{"OnText"}, CallbackStubSet<OnText,4>{"OnText"}}`):
- include/mpcabi/rpc/callback.hpp:343-347: the `CallbackStubs` constructor calls `registerInto` on every set, into one registry. It does no dedupe.
- include/mpcabi/rpc/callback.hpp:320-331: `registerInto` calls `registerCallbackType`, then appends `&CallbackStub<T,I>::call` for I=0..N-1. It never looks at the existing `slotCount`.
- include/mpcabi/rpc/traits.hpp:345-357: when the type key and the name both match, `ensureCallbackType` returns the existing entry. It does not throw and does not reset `slotCount`.
- include/mpcabi/rpc/traits.hpp:332-342: the private `registerCallbackSlot` writes `slots[slotCount++]`. Its only check is `>= MaxCallbackSlotCount`, which is 16 (limits.hpp). It checks neither the index nor duplicate bytes.
- Result: 8 slots with no error; `slots[4..7]` hold the bytes of `CallbackStub<OnText,0..3>::call`.

Dispatch:
- runtime.hpp:1139-1150 (materialize): `callbackSlotCountById` returns 8. `bindSlot` (callback.hpp:471-491) picks the lowest free index, which is 4 for the fifth callback, and stores a binding {slotIndex 4, obj5}. `callbackSlotById(typeId,4)` then returns the stub<0> bytes. `importCallback` (runtime.hpp:280-300) follows the same pattern.
- runtime.hpp:1555-1565 and 1594-1605: the stub calls `invokeRemoteCallback<T>(TSlot=0)`. That goes through `resolveCallb

## [confirmed] [medium] Value deserialization bit-casts untrusted peer bytes into bool and enum types, which is UB for invalid representations
include/mpcabi/rpc/stack.hpp:310 (scope rpc-serialization)

`readArgument` for `TransferKind::Value`, the default for every trivially copyable type (traits.hpp:485-488), calls `CallReader::read<T>()`. That reaches `__builtin_bit_cast(TType, bytes)` (or the memcpy fallback) on bytes chosen by the peer. A bool, or a struct with bool members, has only two valid object representations. A byte such as 0x02 produces a value for which no valid representation exists, which is UB under the bit_cast rules. GCC and Clang load bool assuming the range 0..1, so branches and table lookups can go wrong or out of bounds. C enums without a fixed underlying type are similarly affected. SECURITY.md requires peer-originated payloads to be range-checked before use.

Failure scenario: The server binds `extern "C" const char* status_name(bool ok) { static const char* n[2] = {"bad","ok"}; return n[ok]; }`. A misbehaving client writes 0xFF as the bool argument. In an optimized build, `n[ok]` can index out of bounds or the function can take an impossible path.

Suggested fix: Validate bool wire bytes before materializing the value (read as unsigned char and reject anything other than 0 or 1). Add a trait hook for per-type validation of Value types such as enums.

Verifier: confirmed (low): I traced the full path and found no guard that rejects the bad byte.

Server path, peer bytes to bool:
1. `runtime.hpp:415-441` (`runServer`) calls `dispatchRequest`, which calls `dispatchRequestBody` (`runtime.hpp:1039-1049`).
2. `copyMessageToStack` (`runtime.hpp:1391-1415`) checks only the extents and byte count, then copies the payload bytes unchanged and calls `setExtents`.
3. `dispatchFunctionRequest` calls `collection->dispatch(name, ...)` (`runtime.hpp:1074-1087`). `FunctionCollection::dispatch` looks the function up by name only (`function_collection.hpp:89-93, 123-134`).
4. `dispatchFunction<TFunction>` and `dispatchFunctionImpl` call `readArgument<bool>` (`function_collection.hpp:137-157`).
5. `IpcTypeTraits<bool>` falls back to the default `TransferKind::Value` (`traits.hpp:38-43`). Nothing in the repo specializes it for bool or enums (grep finds none). `readArgument` then calls `reader.read<bool>()` (`traits.hpp:482-488`).
6. `CallReader::read` (`stack.hpp:699-707`) only checks that the type is trivially copyable and its alignment. `readObjectAt` (`stack.hpp:290-321`) calls `checkRange`, which passes for offset 0, size 1, `top_` 1. Line 310 then runs `__builtin_bit_cast(bool, bytes)` on the peer's byte. The C++17 fallback at lines 316-319 memcpy's the same byte into a bool.

Reachable through the public API, no raw shared-memory write needed:
- The wire format has no signature or type fields (`wire.hpp:92-150`), and `Remote::get<T>` binds by name only (`remote.hp

## [confirmed] [medium] Address-based callback reuse merges distinct handler objects that occupy the same address
include/mpcabi/rpc/remote.hpp:321 (scope rpc-serialization)

`registerCallback` copies the handler into the runtime (`new HandlerType{...}`, callback.hpp:408) but keys reuse on the caller's object address (remote.hpp:316-327, 440-465). Once the original object's lifetime ends, a new object at the same address, for example the next loop iteration's local lambda, matches the still-live registration. It receives the old materialized pointer, and calls run the old handler copy. callbacks.md promises reuse only for "the same lvalue callable object".

Failure scenario: `for (int i = 0; i < 2; ++i) { auto h = [i](mpcabi::CallbackCall&, int v) noexcept { return v + i; }; guards.push_back(remote.registerCallbackWithGuard<Callback>("Callback", h)); }`. `h` typically occupies the same stack slot each iteration, so `guards[1].get() == guards[0].get()`. Calling it returns v + 0 instead of v + 1, with no error.

Suggested fix: Do not key reuse on the raw address of an object that the registration does not retain. Either drop implicit reuse, or make it explicit with a caller-provided token or handle.

Verifier: confirmed (medium): I could not refute it. I traced the code from the public entry point to the wrong dispatch, and nothing on the way checks for or prevents it.

1. **Entry point.** `registerCallbackWithGuard<Callback>("Callback", h)` (include/mpcabi/rpc/remote.hpp:266-268) is called with an lvalue, so `THandler` is deduced as `L&`. It forwards to the two-argument `registerCallback` (remote.hpp:307), where `THandler` is again `L&`.

2. **The key is the caller's address.** At remote.hpp:316 the code calls `callbackHandlerAddress<L&>(handler)`. That function (remote.hpp:443-445) returns `std::addressof(handler)`, the address of the caller's object. Only temporaries get `nullptr`.

3. **The lookup checks almost nothing.** Under `callbackRegistrationsMutex_`, remote.hpp:319-326 calls `findReusableCallbackRegistration`. That function (remote.hpp:456-462) matches on only four things: `active`, `localTypeId`, the address, and `ownerCount != nullptr`.
   - `localTypeId` is the callback signature id from `registry_.callbackTypeId<TCallback>()` (remote.hpp:315, traits.hpp:243-250). It is not the handler type, and there is no generation or content check.
   - On a match, the code increments `ownerCount` and returns the old `remotePointer`.
   - The new handler is never exported.

4. **The registration keeps a copy, not the caller's object.** On first registration, `exportCallbackHandler` (runtime.hpp:159-165) calls `CallbackStore::exportHandler`. There, `HandlerType` is `decay_t<L&>`, which is `L`, so `ne

## [confirmed] [medium] Remote::registerCallback mutates the shared TypeRegistry without synchronization
include/mpcabi/rpc/traits.hpp:367 (scope rpc-serialization)

`Remote::registerCallback` calls `registry_.registerCallbackType<T>(name)` before taking `callbackRegistrationsMutex_` (remote.hpp:314-318). `ensureCallbackType` writes `entries_[count_]` (a 512-byte name, the key and the dispatcher) and increments `count_` non-atomically (traits.hpp:367-373). Meanwhile other threads read the same registry without a lock: `findEntry`, and `callbackTypeId` inside `exportCallbackHandler` (runtime.hpp:161). Concurrent use of one Remote is supported (test AllowsConcurrentCallsFromOneRemote), and the documented C facade in docs/remote-c-abi.md (`edge_display`) registers a callback on every call.

Failure scenario: Two client threads register two not-yet-known callback types at the same moment. Both read `count_ == 0` and both fill `entries_[0]`. One type is lost or its name is torn. The next `callbackTypeId<T>()` either throws "callback type is not registered" or returns the other type's wire name, so the callback is exported under the wrong type.

Suggested fix: Hold a registry lock around `registerCallbackType` and around every registry read in Remote/Runtime. Alternatively, require all callback types to be registered when the Remote is constructed and treat the registry as immutable afterwards.

Verifier: confirmed (low): I traced the full code path and could not find anything that rules the race out. The finding holds.

Write path (no lock held):
- include/mpcabi/rpc/remote.hpp:314 calls `registry_.registerCallbackType<TCallback>(name)`. Line 315 calls `registry_.callbackTypeId<TCallback>()`. `callbackRegistrationsMutex_` is only taken at line 318.
- include/mpcabi/rpc/traits.hpp:345-375 (`ensureCallbackType`) is a check-then-act on plain members: `entries_` (line 451) and `std::size_t count_` (line 454).
  - It calls `findEntry` (349) and `findEntryById` (358).
  - It then writes `entries_[count_]` (367-372: key, the 512-byte `CallbackTypeId` from ids.hpp:29 and limits.hpp:38, the dispatcher, `slotCount`, `active`).
  - Finally it does `++count_` (373).
  - TypeRegistry has no mutex and no atomics.

Readers on other threads (also unlocked):
- runtime.hpp:161 reads `registry_->callbackTypeId<T>()` before taking `callbacksMutex_` at line 162.
- runtime.hpp:275/280/300 (`importCallback`) and 1139/1149 (materialize dispatch) also read it.
- The Runtime holds a pointer to the same `Remote::registry_` (remote.hpp:169, runtime.hpp:83 and 1424).

The registry cannot be pre-populated:
- The default `IpcTypeTraits` for function pointers has no `init` hook (traits.hpp:46-59), so `UseTypes` cannot pre-register callback types.
- `registry_` is private (remote.hpp:584), and `runtime().registry()` is const.
- So the first `registerCallback<T>` on any Remote always writes to the registry.

Concurrent use of

## [unverified] [low] pointerInfo() reports null and unknown peer pointers as readable/writable in this process
include/mpcabi/rpc/callback.hpp:94 (scope rpc-serialization)

PointerInfo is documented as describing "what mpcabi can prove about one pointer value", but the code claims more than it can prove:
- `pointerInfo()` returns readableHere=true for nullptr (callback.hpp:86).
- It returns `Local` with readableHere/writableHere=true for any pointer without an attached copy, including arbitrary peer-supplied values (callback.hpp:94).
- For a SharedStackCopy it reports the original remote address as `address` and marks it readable here, although only the copy is readable.
- The SharedHeap, Remote, Ambiguous and Invalid locations are never produced.

Failure scenario: A handler does `auto info = call.pointerInfo(p); if (info.readableHere) std::memcpy(dst, info.address, n);`. A null `p`, or a raw peer pointer with no copy, gets dereferenced. For a copied string, the code reads the remote address instead of the local copy.

Suggested fix: Return readableHere=false for Null. Classify unknown pointers as Ambiguous or Remote with readable/writable false, or as SharedHeap only after a heap check. For SharedStackCopy, return the local copy's address.

## [unverified] [low] CallWriter copy-back records are never cleared, so a ManualCall invoked twice re-applies stale copy-backs
include/mpcabi/rpc/manual_call.hpp:129 (scope rpc-serialization)

`ManualCall::invoke` restores the stack to the construction checkpoint (manual_call.hpp:121-142), but `writer_.copyBackCount_` is never reset, and nothing in CallWriter clears `copyBacks_` (stack.hpp:607-624, 649-656). A later invoke on the same ManualCall replays every earlier record against the new response. Each replay either writes into an earlier destination, or throws "outside used extents" after the remote side has already run. Records keep accumulating until "too many copy-back records".

Failure scenario: An encoder retries a call. It registers `copyBackOnReturn(tmp, block(a), n)` and calls `invoke(a)`; on failure it pushes new data and calls `invoke(b)`. The retry copies response bytes into `tmp` again, which is a stray write if `tmp` has gone out of scope. After 16 retries, the call throws.

Suggested fix: Reset the copy-back table in `invoke()`, both after `performCopyBacks` and in the catch path. Alternatively, give CallWriter a `clear()` method and call it whenever the stack is restored.

## [api unverified] [high] Callback pointers only work on the registering client thread and the active server session thread
include/mpcabi/rpc/runtime.hpp:1553-1591 (CallbackStub::call finds its target through thread-local Runtime::current()); runtime.hpp:312-342 (invokeRemoteCallback looks the slot up in the current runtime and sets destinationThreadId = binding.ownerThreadId); runtime.hpp:1132-1154 (__mpcabi_materialize_callback records ownerThreadId = the registering client thread); runtime.hpp:455-477 (canDispatchWhileWaiting refuses a CallbackCall addressed to another logical thread); include/mpcabi/rpc/remote.hpp:618-623 (one Runtime and one CallbackStore per session, all sharing one stub registry); docs/callbacks.md:30,38

Problem: The pointer the server receives is `&CallbackStub<T, slot>::call`. It is one process-global function that finds its target through the thread-local `Runtime::current()` plus a slot index into that session's CallbackStore. This has three consequences.
(a) Every session that fills slot k for type T gets the same pointer value.
(b) The pointer only works on the server session thread, while that thread is serving a request from the same client. On any other thread `Runtime::current()` is null and the stub quietly returns `ReturnType{}` (the test CallbackStubWithoutRuntimeUsesFailurePolicy confirms this).
(c) On the client, the binding records the thread that registered the callback. A waiting client thread refuses to run a CallbackCall addressed to a different thread, so the call is parked forever.
docs/callbacks.md describes the pointer as "meaningful in the connected server process" and the stub count as per process. Neither is true.

Impact: Three reproducible failures:
1) Publish/subscribe server API: clients A and B each register OnEvent and receive the same pointer. When B calls publish(), both stored pointers run B's handler and A is never notified.
2) A server timer or worker thread that calls a stored callback gets 0/void back and a thread-local last error nobody reads.
3) vector_math pattern: initialize() registers OnRange on the main thread, then a worker thread calls visit_ranges_until(). The server sends the callback to the main thread, the worker parks it, the server session waits for the callback reply and the worker waits for the function reply. That is a permanent deadlock, because established calls have no timeout. Local mode works, so the "same API local or remote" promise breaks.

Proposal: 1) Route each CallbackCall to the client thread that is waiting in the enclosing conversation (the request's sourceThreadId), not to the thread that registered the callback.
2) Give each (session, object) its own stub pointer by allocating stub slots from one process-wide pool, and dispatch by slot rather than by Runtime::current().
3) When a stub is called with no valid context, fail loudly through a documented policy instead of returning a default value.
4) Document the remaining rule (callbacks are synchronous only) and add tests with two clients and with registration and use on different threads.

## [api unverified] [high] Remote::get<T,TSlot>() returns shared global trampolines that silently rebind
include/mpcabi/rpc/remote.hpp:73-151 (RemoteFunctionPointerSlot keeps static runtime_ and functionName_); remote.hpp:236-247 (get); remote.hpp:422-438 (rememberResetter silently overwrites the token); docs/manual-stack-calls.md:7; README.md:84-100; tests/test_rpc.cpp:658,686,718-719 (the tests need slots 1-3 to avoid collisions)

Problem: Each (signature, TSlot) pair has a single static binding. A second get() with the same signature rebinds that trampoline without any error, so every earlier pointer of that type now calls the new function name on the new runtime. Typedef names do not separate them: `using Add = int(*)(int,int); using Sub = int(*)(int,int);` are the same type, and get<Add>("add") and get<Sub>("sub") return the same pointer. When the later Remote closes, unbind() clears the slot, and the earlier pointer starts throwing "remote function pointer is not bound" even though its own Remote is still alive.

Impact: C APIs often have several functions with one signature, for example `int (*)(handle)` for close, flush and reset. After `gClose = r.get<HandleFn>("close"); gFlush = r.get<HandleFn>("flush");`, gClose calls "flush". Two Remotes connected to different services that export the same signature send calls to the wrong server. The README's minimal example teaches exactly this pattern and gives no warning.

Proposal: Minimum fix: make get() throw when the (TFunction, TSlot) trampoline is already bound to a different (runtime, name) that is still live; correct code is unaffected. Better fix: treat slots as a pool (first free of N per signature, error when exhausted, like callback stubs), or key trampolines on a user tag or non-type template parameter such as `get<FooCloseTag>()`, so two distinct functions can never share one. Document the rule in a README "sharp edges" section.

## [api unverified] [high] Pointer arguments are handled by hidden rules that differ by direction and are wrong for common C signatures
include/mpcabi/rpc/traits.hpp:37-43 (the default Kind is Value for every type, pointers included), traits.hpp:457-478; include/mpcabi/rpc/runtime.hpp:1337-1369 (recordCallbackCStringCopy runs strlen on every char*/const char* callback argument, copies it, and never copies back); include/mpcabi/rpc/callback.hpp:110-141; examples/vector_math/vector_math_rpc_traits.hpp:12-23 together with examples/vector_math/vector_math_remote.cpp:283-307; docs/payload-transfer.md:10; SECURITY.md:20-22

Problem: Calls to the server: a pointer argument is silently sent as a raw address. `remote.get<int(*)(const char*)>("print")("hi")` compiles and sends the client's address of "hi", which the server then dereferences. In the flagship example the same type, `const std::uint32_t*`, is a valid shared-heap pointer for load_range and a client-local buffer for sum_buffer. Only a hand-written stack push keeps sum_buffer correct, and nothing enforces it.
Callbacks to the client: every `char*` argument is assumed to be a NUL-terminated input string. The stub runs strlen on it and attaches a one-way copy. With a curl-style `size_t (*)(char* data, size_t size, size_t n, void* user)` or an output buffer `int (*)(char* out, size_t cap)`:
- the server reads past the end of a non-terminated or uninitialized buffer;
- binary data is cut at the first zero byte;
- anything the client writes is lost.
The handler also receives the server's raw pointer, so the natural `std::puts(text)` without `call.resolveNullTerminated` dereferences a server address in the client process.

Impact: Crashes, wrong data and reads of server memory, all through the typed API, with no compiler warning.

Proposal: Make pointer transfer opt-in: add a static_assert in the primary IpcTypeTraits for pointer types unless a trait or wrapper says how to transfer them. Provide wrapper types: SharedHeapPtr<T> (raw pointer, checked against the heap), In/Out/InOut buffer adapters with copy-back, and CString. Apply the automatic callback copy only to const char* (or only on request), never run strlen on a non-const char*, and pass already-resolved values to callback handlers.

## [api unverified] [high] Server, RemoteCallbackGuard, ManualRemoteFunction and SharedHeapAllocator hold borrowed references that can dangle silently
include/mpcabi/rpc/remote.hpp:689-703,747-756,905-912 (Server keeps a const FunctionCollection& and a const TypeRegistry* taken from CallbackStubs, and starts its threads in the constructor); remote.hpp:672-673; include/mpcabi/rpc/callback.hpp:661-717 (RemoteCallbackGuard stores a Remote*) with remote.hpp:182-217 (Remote is movable); include/mpcabi/rpc/manual_call.hpp:172-206 (ManualRemoteFunction stores a raw Runtime*, is copyable, and is not reset by Remote::close(), unlike get() trampolines; see remote.hpp:219-229,570-581); include/mpcabi/heap/allocator.hpp:30,90 with include/mpcabi/heap/shared_heap.hpp:206-207,245-246

Problem: Several handles borrow from objects that callers can easily destroy or move first, and nothing prevents it (no deleted rvalue overloads, no shared ownership, no invalidation):
- `Rpc::Server s{"ep", makeFunctions()};` and `Server{ep, fns, CallbackStubs{...}}` both compile. The temporary dies at the end of the statement while the accept and session threads keep reading it. bind() on the original collection after the Server starts races with dispatch.
- `auto g = r.registerCallbackWithGuard<OnText>(...); remotes.push_back(std::move(r));` leaves g pointing at the moved-from Remote. g.reset() then does nothing, so the server slot leaks; if the moved-from object is gone, reset() is a use-after-free.
- `auto f = remote.getManual<F>(...); remote.close(); f();` uses the destroyed Runtime, whereas a get() pointer in the same situation throws.
- A SharedHeapAllocator built from h.heap() keeps pointing at the old object after `auto h2 = std::move(h);`.

Impact: Use-after-free and resource leaks from ordinary C++ patterns (factories, containers, moves), with no diagnostic.

Proposal: - Server: store FunctionCollection and CallbackStubs by value (both are fixed-size), or at least delete the rvalue overloads.
- Remote: either make it non-movable (return a unique_ptr), or have guards and manual functions hold a shared or weak session handle so that moves and close() invalidate them safely.
- Heap handles: same choice for allocators.
- Document a single "what must outlive what" table.

## [api unverified] [high] Function pointers from get() throw C++ exceptions, while callback stubs hide failures as a default value
include/mpcabi/rpc/remote.hpp:117-144 (the trampoline invoke throws RpcError, TransportError or StackError); remote.hpp:76-77 and include/mpcabi/rpc/manual_call.hpp:167-168 (only the non-noexcept TReturn(*)(TArgs...) form is specialized); include/mpcabi/rpc/callback.hpp:274-291 (CallbackPolicy returns a value-initialized result); include/mpcabi/rpc/runtime.hpp:1553-1631, 375-382; docs/manual-stack-calls.md:7; docs/callbacks.md:80-82

Problem: get<T>() exists so the result can be passed "through APIs that require an actual function pointer", that is, to C code. Yet calling that pointer throws C++ exceptions on any transport or remote failure, and unwinding through C frames is undefined behavior (and terminates through noexcept frames). A no-throw signature cannot be requested: get<int(*)(int) noexcept> and getManual<... noexcept> do not compile, although bind(), FunctionTraits, IpcTypeTraits and CallbackStub all accept noexcept types.
The other direction behaves the opposite way. Callback stubs catch everything and return ReturnType{}. For a status-code callback where 0 means success, a lost connection is reported as success. The only signal is a thread-local last error, reachable from C++ only through mpcabi::detail or the C header. The hook that would change this, CallbackPolicy, is undocumented and can only be set per signature.

Impact: A C library holding the README's `add` pointer and calling it after the server exits gets a C++ exception unwinding through C code. An `int (*)(const char*)` callback that uses 0 for success reports success after the client is gone.

Proposal: Give both directions one documented failure policy. Accept noexcept signatures in get() and getManual(), and generate trampolines that catch exceptions and apply the policy (fallback value plus last error, or a user hook); make non-throwing the default for C function-pointer types. Keep a throwing C++ callable for C++ callers. Document CallbackPolicy or make it a per-registration argument, and expose a public mpcabi::lastError().

## [api unverified] [high] Thread-safety and shutdown rules are undocumented; one client closing mid-call kills the whole server, and destroying the Server from a handler deadlocks
include/mpcabi/rpc/remote.hpp:236-247,422-438 (get() changes resetters_ without a lock); remote.hpp:117-144 (the trampoline keeps using a raw Runtime* after releasing the slot lock); remote.hpp:219-229,393-397 (close(); runtime() is noexcept but dereferences null after close or move); include/mpcabi/rpc/runtime.hpp:1089-1096 (sendResponse is noexcept but calls SharedChannel::send, which throws once either side has closed, see include/mpcabi/rpc/channel.hpp:94-97); remote.hpp:627-635,706-720,786-804,895-903 (run(), ~Server and the accept loop all join threads); tests/test_rpc.cpp:367-401

Problem: Concurrent calls through one Remote are tested, so they are part of the contract. Nothing says which other operations are thread-safe, and several are not:
- Two threads calling get() race on resetters_.
- close() or the destructor on one thread destroys the Runtime that another thread's call is still using.
- When that client closes, the server worker still handling the request reaches `sendResponse() noexcept`, send() throws "cannot send on a closed shared channel", and std::terminate kills the server process together with every other client's session.
- On the server, `extern "C" void shutdown() { gServer.reset(); }` deadlocks: the session thread waits to join the accept thread, while the accept thread waits to join that session thread in stopSessions().
The README's polling loop avoids the deadlock without saying why.

Impact: An ordinary multi-threaded shutdown in one client can crash a shared server, and the obvious server-shutdown code hangs.

Proposal: - Document thread-safety per method (calls, register, requestStop versus close, move, destroy).
- Lock resetters_.
- Keep the Runtime alive for in-flight calls through a shared handle, or make close() fail them.
- Make sendResponse treat a closed peer as "drop the response".
- Detect ~Server being run on a worker thread, and offer requestStop() plus wait() as the supported way to shut down from a handler.
- Add a Shutdown section to the docs.

## [api unverified] [high] Heap allocation rules: C-style names but it throws, one-segment size limit, and only the owner can grow
include/mpcabi/heap/shared_heap.hpp:86-93,209-216,248-255,269-276; src/heap/shared_heap.cpp:559-609 (throws HeapError; returns nullptr only for 0 bytes), 907-925 (growLocked returns false for any handle that is not the owner), 989-1003 (an allocation must fit in one segment); examples/readme/peer.cpp:39-49,93-100,232-236; examples/vector_math/vector_math_engine.cpp:105-109; docs/remote-c-abi.md:219-233; include/mpcabi/heap/allocator.hpp:45-48

Problem: malloc, calloc and free carry C names and no note that they throw. They throw HeapError on exhaustion or size overflow, and return nullptr only for a 0-byte request; the C ABI returns NULL plus a last error instead. Every example checks `if (p == nullptr)`, so those failure branches never run and the exception escapes:
- examples/readme/peer.cpp: owner_allocate_text is `extern "C" ... noexcept`, so exhausting its 64 KiB heap (a few ~8 KiB allocations that are never freed) calls std::terminate and kills the owner server.
- docs/remote-c-abi.md: edge_frame_create lets HeapError escape a C-ABI entry point.
Other unstated rules:
- A single allocation can never exceed one segment.
- An oversized request on the owner grows the heap to maxSegments before failing, permanently committing the whole reservation as shared memory.
- ClientHeap and other non-owner handles can never grow, so client allocations are limited to the segments the server has already created (initially one). The remote-c-abi design, where the client allocates frames, therefore caps out quickly.
- SharedHeapAllocator throws bad_alloc at run time for over-aligned T instead of failing to compile.

Impact: Server crashes, or undefined behavior at the C boundary, under memory pressure, in code copied from the official examples.

Proposal: Encode the contract in the names: allocate() that throws, plus tryAllocate() noexcept that returns nullptr and sets the last error; keep the C names only in the C API. Reject requests larger than a segment before growing the heap. Document owner-only growth and the size cap, or let clients ask the owner to grow. Turn the over-alignment check into a static_assert, and fix the examples and docs.

## [api unverified] [high] Transport, runtime and heap-layout internals are public API through the umbrella headers
include/mpcabi/rpc.hpp:9-20; include/mpcabi/rpc/wire.hpp:20-215; include/mpcabi/rpc/channel.hpp:34-442 (send, receive and close take a ChannelSide even though the object already stores side_: lines 83,107,174); include/mpcabi/rpc/listener.hpp:30-700 (also initializeListenerState and checkedEndpointName at namespace scope); include/mpcabi/rpc/runtime.hpp:71-477 (about 25 public methods, including setCurrent, rebindRegistry, runServer, callFunction and invokeRemoteCallback); include/mpcabi/rpc/callback.hpp:358-659; include/mpcabi/rpc/traits.hpp:174-193,277-305; include/mpcabi/rpc/remote.hpp:393-397,613-683,729-744; include/mpcabi/heap.hpp:9-16 with include/mpcabi/heap/shared_structs.hpp and include/mpcabi/heap/fault_mapping.hpp:106-125; examples/vector_math/vector_math_remote.cpp:254-325; docs/shared-heap.md:50

Problem: include/mpcabi/detail/README.md marks only mpcabi/detail as non-public, so everything else is API by default. <mpcabi/rpc.hpp> exposes the wire structs, the listener slot state machine, SharedChannel, the frame machinery and CallbackStore, all in namespace mpcabi beside the user-facing classes. Remote::runtime() and Server::runtime() hand out the whole Runtime, and the flagship example builds every manual call as `ManualCall{remote().runtime(), ...}`.
Some of these calls are actively unsafe:
- `SharedChannel::send(ChannelSide::Server, msg)` from a client puts the message in the client's own inbound queue.
- `close(otherSide)` sets the peer's close flag.
- `Runtime::setCurrent()` redirects every callback stub on the thread.
- `unregisterFaultMappedHeap()` disables fault handling for a live heap.
docs/shared-heap.md says allocator metadata is not part of the public ABI, yet HeapControlBlock and BlockHeader ship in <mpcabi/heap.hpp>.

Impact: At 1.0 all of these layouts and methods freeze, which also freezes the wire format and the threading design. Users who reach for them, as the example does, bypass every invariant.

Proposal: Move the transport, wire, listener, runtime-internal, callback-store and heap-layout types into mpcabi::detail (or an explicitly unstable namespace). Split <mpcabi/rpc.hpp> into a user API (Server, Remote, FunctionCollection, CallbackStubs, CallbackCall, ManualCall, traits) and a separate transport header. Replace Remote::runtime() with remote.manualCall<R>("name"). Drop the redundant ChannelSide parameters.

## [api unverified] [high] No getting-started guide or sharp-edges page, and several docs contradict the code
README.md:39-102; docs/README.md:1-14; examples/readme/ (no README; the peer modes appear only in peer.cpp:259-284); docs/remote-c-abi.md:150; docs/shared-heap.md:57; docs/callbacks.md:21-25,38; docs/architecture.md:16; tests/test_readme_example.cpp:59

Problem: As the user reported, there is no quickstart:
- The README snippet "shows the API shape only".
- Nothing explains how to build and run the examples/readme peer, and there is no complete program you can compile and run.
- docs/README.md is just an index.
The hazards found in this review are undocumented or reduced to one sentence in manual-stack-calls.md: trampoline aliasing, callback thread and session affinity, raw-pointer defaults, exceptions through function pointers, borrowed lifetimes, the 32-function limit, connect not waiting for the server, and shutdown from inside a handler.
Several statements are wrong:
- docs/remote-c-abi.md:150, `ServerHeap{name, 64 MiB, 1 MiB, 64U}`, throws at startup: 64 segments exceeds the limit of 32, and 64 MiB exceeds 32 × 1 MiB (src/heap/shared_heap.cpp:784-806).
- docs/shared-heap.md:57 says Linux uses sigaction, but fault-backends.md says userfaultfd is the default.
- docs/callbacks.md:38 says the stub count is per process; it is per session.
- docs/architecture.md:16 says the timeout covers rendezvous, but connect fails immediately if the server is not up yet, which is why the tests sleep 1.5 s before connecting.
- docs/callbacks.md:21-25 pairs a noexcept handler with the throwing resolveNullTerminated.

Impact: New users copy examples that throw or crash, and walk into the high-severity traps without warning.

Proposal: Add docs/getting-started.md: build commands for Linux and MSVC, a compiled two-process minimal example with exact run commands, error handling, and the safe shutdown pattern. Add docs/sharp-edges.md with one entry per hazard and its safe pattern. Fix the contradictions above, and compile the README snippets as targets so they cannot drift.

## [api unverified] [medium] Exception types and error reporting are inconsistent, and server-side failures cannot be observed
include/mpcabi/rpc/error.hpp:15-44; include/mpcabi/os/error.hpp:16-21; include/mpcabi/heap/error.hpp:34-51; include/mpcabi/thread/shared_sync.hpp:31-36; include/mpcabi/rpc/listener.hpp:364-367,546-549,556-561,582-592,610-613,646-651; include/mpcabi/rpc/channel.hpp:100,124,276-306; include/mpcabi/rpc/runtime.hpp:375-382; include/mpcabi/rpc/remote.hpp:654-669,805-813,839-847; src/os/windows/shared_memory.cpp:92-95; include/mpcabi/rpc/limits.hpp:32

Problem: Connecting alone can throw four unrelated types: os::Error (endpoint missing, derived name too long), TransportError (protocol mismatch, channel timeout), RpcError (listener timeout, "listener session creation failed") and SharedSyncError. They share only std::runtime_error, and only HeapError carries a code.
The same condition gets a different type depending on where it is detected. A timeout is TransportError in the channel and RpcError in the listener. Remote failures arrive as plain RpcError text, so "function not bound", version skew and an exception thrown by user code look identical.
The thread-local last error is set only on some paths and cleared by every successful send or receive. Errors in server background threads go to those threads' last-error slots, which nobody can read.
Example: an 86-character endpoint (limits.hpp advertises 128) constructs the Server successfully, but every `<ep>.session.N` name exceeds the 95-character object-name limit. Every client then fails with "listener session creation failed" and the server logs nothing.

Impact: `catch (const mpcabi::RpcError&)` around Rpc::connect misses the most common failure, "server not running". Callers have to parse what() strings, and a misconfigured server cannot be diagnosed.

Proposal: Introduce one root mpcabi::Error with an ErrorCode shared with mpcabi_error_code. Wrap os::Error at the RPC and heap boundaries, carry error codes inside Failure messages, expose last error publicly, and add a server error/log callback. Validate the full derived-name length in the Server constructor and document the real endpoint length limit.

## [api unverified] [medium] Versioning: functions match by name only, and protocol mismatches are reported as "not found"
include/mpcabi/rpc/function_collection.hpp:57-86 and include/mpcabi/rpc/runtime.hpp:344-373 (a function call carries only its name); include/mpcabi/rpc/limits.hpp:74-78; include/mpcabi/rpc/channel.hpp:287-307; include/mpcabi/rpc/listener.hpp:364-367,546-549; src/os/windows/shared_memory.cpp:54-62,171 (the object name is Local\<name>.<size>); src/os/posix/shared_memory.cpp:133-136; include/mpcabi/version.hpp:6-9; SECURITY.md:27

Problem: 1) Nothing checks function signatures. The client's get<T>("f") and the server's bind("f", &f) agree only on the string, so a same-size type mismatch goes unnoticed: a client using `int(*)(int,int)` against a server's `float f(float,float)` reinterprets the bytes in both directions. Only reading past the end of the arguments is caught, and only by accident.
2) ProtocolVersion is a hand-bumped integer, and any layout change that alters a struct size never reaches that check. On Windows the size is part of the shared-memory object name, so a mismatched client sees "OpenFileMappingA: file not found", as if the server were down. On POSIX it gets "shared memory size mismatch". The ProtocolMismatch path described in SECURITY.md is effectively dead.
3) There is no runtime version query, and the header-only RPC code has no versioned inline namespace. Two shared objects built against different mpcabi versions can override each other's inline code on ELF platforms, and adding the namespace after 1.0 breaks ABI.

Impact: Client and server are deployed independently, so version skew is the normal case. It produces either silent garbage or a misleading "server not running" error.

Proposal: Store a layout fingerprint (struct sizes and offsets, pointer size, every wire-affecting limit) at a fixed offset, check it before the size-dependent open, and report ProtocolMismatch. Send an optional per-function signature hash with each call and check it on dispatch. Add an inline namespace (for example v0_17), plus mpcabi::version() and mpcabi_version().

## [api unverified] [medium] C heap API cannot follow heap growth because its handles never install the fault-mapping guard
src/heap/c_api.cpp:17-25 (mpcabi_heap_handle holds only the address window and a SharedHeap, no FaultMappingGuard), 200-248, 43-45; src/heap/shared_heap.cpp:1148-1157,1195-1204 (ServerHeap and ClientHeap do install a guard); src/os/posix/virtual_memory_userfaultfd.cpp:13-22 (window reserved as PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS); include/mpcabi/heap/c_api.h:53-84; include/mpcabi/heap/fault_mapping.hpp:78-104

Problem: Segments the owner creates after a C client opens the heap are mapped lazily, either by the fault guard or at the client's next malloc. The C handle has no guard, and the C header offers no way to install one. When a C client dereferences a server pointer into a newly created segment:
- on Linux with userfaultfd (the default), it touches a private zero page, silently reads zeros, and its writes are invisible to other processes;
- on Windows or with the POSIX signal backend, it crashes.
mpcabi_heap_supports_raw_pointers() still returns 1. Separately, a protocol mismatch collapses into the generic error status, and there is no C version query.

Impact: The "stable C ABI" gives silent data corruption or crashes in cases where the equivalent C++ ClientHeap works.

Proposal: Make the create and open functions own a FaultMappingGuard and return an error status if it cannot be installed, or add install/uninstall functions to the C API. Add a protocol-mismatch status and mpcabi_version().

## [api unverified] [medium] Callback de-duplication by handler address returns an old handler copy
include/mpcabi/rpc/remote.hpp:303-327,440-465; include/mpcabi/rpc/callback.hpp:401-416 (the stored handler is a heap copy); docs/callbacks.md:36

Problem: registerCallback stores a copy of the callable, but decides whether a registration already exists by comparing the address of the caller's variable. Any new callable that happens to live at that address while the old registration is still active is treated as the old one: its state is discarded and the old pointer is returned. Example:
`for (int i = 0; i < 3; ++i) { auto h = [i](mpcabi::CallbackCall&, int v) noexcept { return v + i; }; guards.push_back(remote.registerCallbackWithGuard<Cb>("Cb", h)); }`
`h` normally reuses the same stack slot each time, so all three guards share one pointer and run the i == 0 copy. Handlers stored in objects reallocated at a freed address are affected the same way.

Impact: Callbacks silently run with the wrong captured state, with no diagnostic.

Proposal: Remove the implicit address-based reuse. Reuse a registration only when the caller asks explicitly, for example by passing a shared identity or calling a separate registerShared().

## [api unverified] [medium] CallbackCall pointer helpers claim safety they don't provide, and the safe and unsafe names are swapped
include/mpcabi/rpc/callback.hpp:37-59,81-95 (PointerLocation and PointerInfo, documented as what mpcabi "can prove"), 103-108, 110-247

Problem: For any pointer without an attached copy, pointerInfo() returns Location=Local with readableHere and writableHere set, even though the value came from the peer. For nullptr it also reports readableHere=true. The values SharedHeap, Remote, Ambiguous and Invalid are never produced anywhere in the code.
The helper names point the wrong way:
- The short, natural name resolveBuffer() falls back to the raw peer pointer.
- The safe variant is copyBufferFromRemote(), which copies nothing; it returns a view that is valid only during the callback.
- tryResolveNullTerminated() returns a pointer, so nullptr means both "input was null" and "failed", whereas every other try* function returns a bool plus an out-parameter.

Impact: A handler that checks info.readableHere before dereferencing approves arbitrary peer values, contradicting SECURITY.md, and the API steers users toward the unsafe call.

Proposal: Either classify pointers for real (copy → SharedStackCopy; inside a registered heap window via probeFaultAddress → SharedHeap; anything else Unknown with every flag false) or remove PointerInfo. Make the copy-only behavior the default resolve*, rename the fallback to something like unsafeResolveOrRaw*, rename copy* to view*, and make every try* function return a bool.

## [api unverified] [medium] Connecting does not wait for the server to appear, despite the documented handshake timeout
include/mpcabi/rpc/listener.hpp:450-457,530-533; include/mpcabi/rpc/limits.hpp:86-89; docs/architecture.md:16; tests/test_readme_example.cpp:59; tests/test_vector_math_example.cpp:88

Problem: HandshakeTimeout is documented as covering "listener/client rendezvous", but ClientConnector opens the listener's shared memory exactly once. If the server has not created it yet, connect throws os::Error immediately, ignoring the timeout, and with a type that is not an RpcError. There is no readiness signal and no wait-for-endpoint API, so every launcher has to write its own sleep or retry loop; the project's own tests sleep 1.5 s.

Impact: Startup races in exactly the supervised-process setups the README targets, and flaky client startup.

Proposal: Retry the open until the HandshakeTimeout expires, report expiry as a Timeout or NotFound error code, and document that the endpoint exists once the Server constructor returns. Add tryConnect() or waitForEndpoint().

## [api unverified] [medium] Fixed costs and hard limits are built into the protocol
include/mpcabi/rpc/wire.hpp:92-175; include/mpcabi/rpc/channel.hpp:47; include/mpcabi/rpc/runtime.hpp:87,247,259,319-321,339,354,369,388,400,977-985,1231-1241; include/mpcabi/rpc/remote.hpp:132,420; include/mpcabi/rpc/stack.hpp:116-124,483-486,682; include/mpcabi/rpc/limits.hpp:35-62; src/thread/windows/shared_sync.cpp:108-116

Problem: StackBytes and QueueCapacity only limit how much is used, not how much is allocated:
- Every message is a fixed ~193 KiB struct holding three 64 KiB stacks, and every queue holds 16 of them. Each session therefore maps about 6 MiB of shared memory and each Runtime allocates a ~3 MiB pending buffer, even with StackBytes{512}, QueueCapacity{1}.
- A trivial add(40, 2) allocates and copies about 0.75 MiB.
- The client waits for replies by polling with a 1 ms sleep rather than the blocking receive that architecture.md:14 describes. With Windows' default timer resolution that sleep lasts about 15.6 ms.
- On Windows, every send and receive re-opens the named kernel mutex and semaphores.
Limits are compile-time constants: binding a 33rd function throws "too many bound functions". Having more than 16 parked messages throws after a message has already been taken off the queue.

Impact: Memory use and latency far exceed what the settings suggest, and the limits block real C APIs. Once frozen at 1.0, changing any of this is a protocol break.

Proposal: Before 1.0:
- Use a header plus a variable-length payload, sized from the negotiated stack and queue settings.
- Reuse per-Runtime buffers instead of allocating per call.
- Wait on the condition variable or a dispatcher instead of polling, and cache the native handles.
- Make the capacities configurable at run time, and document the cost of each session.

## [api unverified] [medium] Server functions get no session context and the Server has no connect/disconnect hooks
include/mpcabi/rpc/function_collection.hpp:57-86 (bind accepts only function pointers); include/mpcabi/rpc/remote.hpp:613-931; examples/readme/peer.cpp:23-32; examples/vector_math/server.cpp:24; examples/vector_math/vector_math_engine.cpp:35

Problem: Bound functions must be bare C function pointers: no user data, no lambdas, and no way to know which client or session is calling. The Server has no session-start or session-end callback. Per-client resources created through the API, such as VectorFile handles from open_vector, therefore cannot be tied to a session and leak when a client exits without closing them. All server state has to live in globals, as every example shows.

Impact: Long-running servers leak resources, and multi-tenant or per-client designs are awkward to build.

Proposal: Add a currentSession() accessor (id plus a user-data slot) that is valid during dispatch, add onSessionStart and onSessionEnd hooks to the Server, and allow binding lambdas or std::function with an explicit signature.

## [api unverified] [medium] UseTypes is required everywhere but almost never does anything, and its registry is dropped when CallbackStubs are passed
include/mpcabi/rpc.hpp:39-44; include/mpcabi/rpc/remote.hpp:160-171,689-703; include/mpcabi/rpc/function_collection.hpp:50-55; include/mpcabi/rpc/traits.hpp:133-144,218-223; tests/test_registry.cpp:42; docs/remote-c-abi.md:152,199; examples/vector_math/server.cpp:134

Problem: Every connect must spell `mpcabi::UseTypes<...>{}`, even when the list is empty. Listing a type only matters if its trait defines an init() hook, and the only such hook in the repository is in a test. The docs nevertheless list edge_label, VectorFile and const std::uint32_t* for no effect.
When CallbackStubs are passed to the Server, the runtime uses callbackStubs.registry() and ignores the FunctionCollection's registry entirely. Any callback types registered by init hooks are lost, and calls that use them fail with "callback type is not registered".

Impact: Readers wrongly believe types must be listed to be transferable, and registrations disappear silently depending on which Server constructor is used.

Proposal: Make UseTypes optional, or remove it in favor of CallbackStubs as the single way to register. If it stays, merge the two registries or reject the combination at construction, and document exactly when listing a type matters.

## [api unverified] [medium] Inconsistent namespaces, facade and parameter conventions
include/mpcabi/rpc.hpp:26-45; README.md:125-128; docs/architecture.md:5-8; docs/callbacks.md:10-14; docs/remote-c-abi.md:152-158; include/mpcabi/rpc/remote.hpp:56,690-692,716-720; include/mpcabi/rpc/listener.hpp:215-216; include/mpcabi/rpc/runtime.hpp:80-82; include/mpcabi/rpc/limits.hpp:62-68; include/mpcabi/rpc/channel.hpp:38

Problem: Namespaces: the RPC layer sits directly in mpcabi (mpcabi::Server), while the heap, os and thread layers each have a namespace (mpcabi::heap::ServerHeap). mpcabi::rpc exists only as a CMake target name.
The Rpc facade: the Rpc class is a partial second namespace. It aliases Server, Remote and FunctionCollection, but not CallbackStubs, CallbackCall, ManualCall, UseTypes or the size types, so the docs mix both spellings. Rpc::connect duplicates the Remote constructor.
Conventions:
- The same two settings come in different orders and types: Server takes StackBytes then QueueCapacity, Listener takes queueCapacity then stackBytes as raw size_t, and Runtime takes stackBytes then queueCapacity.
- `QueueCapacity{}` means 4, while the Server default is 16.
- Endpoint parameters are const char* in some classes, string_view in others, and both in heap and os.
- Server::run() runs nothing; it only waits.
- SharedStack does not live in shared memory.
- Error types are spread over four namespaces.

Impact: Hurts discoverability, invites swapped raw size_t arguments, and every rename becomes a breaking change after 1.0.

Proposal: Choose one scheme before 1.0, either an mpcabi::rpc namespace without the Rpc class, or a complete Rpc facade. Use strong types for every size, one default per setting, and one string-parameter convention. Rename run() to wait().

## [api unverified] [medium] Server::runtime() and runtimeHandle() return an arbitrary session, and runtime() leaks a reference on every call
include/mpcabi/rpc/remote.hpp:729-744,758-769,923-924

Problem: Both accessors return "the first active session runtime". With several clients connected, that is simply the oldest session, not a client the caller chose. runtime(), labelled a legacy accessor, adds a shared_ptr to runtimeReferenceLeases_ on every call and never removes it until the Server is destroyed. Each such reference keeps a finished session alive, together with its ~6 MiB channel mapping, its ~3 MiB pending buffer and its shared-memory name.

Impact: A server that calls server.runtime() for each request grows without bound, and code using it to reach "the client" talks to an arbitrary one.

Proposal: Remove both accessors from the public API, or replace them with explicit session handles delivered by a connect hook. If a temporary accessor is needed, return a shared_ptr only and deprecate runtime().

## [api unverified] [medium] Compatibility shims in a 0.x API, one of which inflates every callback on the wire
include/mpcabi/rpc/limits.hpp:38,83-84; include/mpcabi/rpc/stack.hpp:367-407; include/mpcabi/rpc/listener.hpp:292-296; include/mpcabi/heap/shared_heap.hpp:64-72; docs/shared-heap.md:16; include/mpcabi/rpc/traits.hpp:91-131,202-232; include/mpcabi/rpc/ids.hpp:29; include/mpcabi/rpc/wire.hpp:56-63; include/mpcabi/rpc/callback.hpp:697-710; include/mpcabi/thread/shared_sync.hpp:221-226; include/mpcabi/thread/event.hpp:15

Problem: A pre-1.0 library already carries backward-compatibility spellings, aliases and deprecated paths:
- The deprecated registration overloads without an explicit name spell callback types with __FUNCSIG__ or __PRETTY_FUNCTION__. Those names differ between MSVC and GCC/Clang and run to hundreds of characters.
- Supporting those long names forces CallbackTypeId to 512 bytes. Every function-pointer argument therefore writes 520 bytes into the per-call stack, about 6% of the default 8 KiB.
- completeAccept() still throws away the tryCompleteAccept() result, the mistake behind the orphan-worker bug fixed in 0.17.2.
- Also present: createOrOpenAt ("kept for compatibility"), DefaultOperationTimeoutMs, SharedStack::pointer wrappers, three identical accessors on RemoteCallbackGuard (get(), remotePointer() and operator*), and duplicate SharedMutex* and ManualResetEvent aliases.

Impact: Each shim becomes a 1.0 commitment. The callback-name shim also bloats the wire format and breaks interoperability between toolchains.

Proposal: Delete the shims while still in 0.x. Require explicit callback names and shrink CallbackTypeId to a short name or a 64-bit hash, and keep one accessor per concept.

## [api unverified] [low] Copy-back and push use different handle types and units, and ManualCall has no copy-back
include/mpcabi/rpc/stack.hpp:534-560,605-624; include/mpcabi/rpc/manual_call.hpp:53-101; examples/vector_math/vector_math_remote.cpp:317-325; docs/remote-c-abi.md:95-98

Problem: push() returns a RemoteStackAddress<T>, measured in elements. copyBackOnReturn() instead needs a StackBlock measured in bytes, plus a separate element count, and is reachable only through call.writer(). The flagship example has to build `StackBlock{remoteValues.offset(), uint32_byte_count(count)}` by hand. Mixing up bytes and elements silently copies back too little, or throws.

Impact: Boilerplate that is easy to get wrong for the most common output-parameter pattern.

Proposal: Add ManualCall::pushOutput<T>(destination, count), or a copyBackOnReturn(T*, RemoteStackAddress<T>) overload that works out the sizes itself, and stop exposing StackBlock in the user API.

## [api unverified] [low] No [[nodiscard]] anywhere in the public headers
include/ (a search finds no [[nodiscard]]); for example include/mpcabi/rpc/remote.hpp:236-307; include/mpcabi/rpc/callback.hpp:110-247; include/mpcabi/rpc/listener.hpp:239-296; include/mpcabi/rpc/channel.hpp:128-171; include/mpcabi/heap/shared_heap.hpp:86-93

Problem: Several return values whose loss is a bug can be ignored silently:
- registerCallback(): dropping the result leaks one of the 16 server slots per callback type until the Remote closes.
- registerCallbackWithGuard(): used as a bare statement, it unregisters immediately.
- get() and getManual() results can be discarded.
- The try* functions: ignoring the bool leaves the output parameters null.
- tryCompleteAccept(): ignoring its result was the cause of the orphan-worker bug fixed in 0.17.2.
- malloc().

Impact: Free compile-time protection is missing on exactly the functions whose misuse leaks resources or breaks lifetimes.

Proposal: Add [[nodiscard]] to factories, guards, try* functions and allocators, and mark RemoteCallbackGuard [[nodiscard]] at class level.


## [confirmed by separate re-review] Transport findings (channel/listener), all removed or fixed by the v3 transport
1. CRITICAL: WireQueue head/tail/count read from shared memory used as indices without range checks (channel.hpp:395-420) -> v3 mailboxes have no indices; validate every internal field from a snapshot.
2. CRITICAL: SharedChannel::close() stores the closed flag and notifies without the queue mutex -> lost wake-up, permanent hang (channel.hpp:174-183) -> v3: CLOSED bit in the waited word.
3. HIGH: waitForReturn parks an already-dequeued message; parkPending throws when full and drops it (runtime.hpp:977-998, 1232-1241) -> v3: no parking.
4. HIGH: server builds a std::string_view from the peer-written 128-byte ListenerSlot::sessionEndpoint without a guaranteed NUL -> OOB read (listener.hpp:403-413, remote.hpp:621) -> v3: names are never read from shared memory; snapshot + bounded validation for every slot field.
5. MEDIUM/HIGH: Runtime::requestStop() builds a ~193 KiB WireMessage on the native stack (runtime.hpp:447-453).
6. LOW: waitForReturn 1 ms poll latency floor (runtime.hpp:977-985).
Listener slot state machine itself: no race found (all transitions under the listener mutex; conditional Creating->Accepted).
