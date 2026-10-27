# Sharp bits

A call through mpcabi reads like a local call, but it copies only values, runs on threads that mpcabi chooses and can
fail on its way. The code comes from [tests/docs/sharp_bits.cpp](../tests/docs/sharp_bits.cpp). Read the first group,
then those of the features that you use:

- Every program: [1](#1-pointers-and-c-strings-are-not-copied) to
  [7](#7-only-the-shape-of-a-signature-is-checked),
  [9](#9-kept-pointers-can-reach-another-connection) and
  [11](#11-each-calling-thread-takes-a-link-and-a-server-thread).
- Callbacks: [8](#8-callbacks-run-on-other-threads) to
  [10](#10-a-handler-that-calls-the-server-through-another-client-can-deadlock), and
  [12](#12-close-clients-and-destroy-servers-outside-dllmain-dll-static-destructors-and-handler-locks).
- Shared heaps: [14](#14-one-allocation-fits-in-one-segment-and-only-the-owner-grows-the-heap) and
  [15](#15-system-calls-on-heap-memory-this-process-has-not-mapped-yet).
- DLLs: [12](#12-close-clients-and-destroy-servers-outside-dllmain-dll-static-destructors-and-handler-locks).
- `fork()`: [13](#13-fork-without-exec-while-connected-is-not-supported).

## 1. Pointers and C strings are not copied

<!-- test: DocSharpBits.PushedCStringTravelsWithTheCall -->
<!-- test: RpcTraits.PointerArgumentsArriveRaw -->

<!-- snippet: tests/docs/sharp_bits.cpp#c-string-trap -->
```cpp
// The server binds std::size_t length(const char* text) { return std::strlen(text); }.
const auto length = client.get<std::size_t (*)(const char*)>("length");
return length("hello");
```

The server's `strlen()` reads its own memory at the client's address: whatever lies there, or nothing, which crashes
the server. mpcabi copies the bytes of each argument, and the bytes of a pointer are an address
([payload model](concepts/payload-model.md#no-implicit-copies)). Copy the string into the call:

<!-- snippet: tests/docs/sharp_bits.cpp#c-string-fix -->
```cpp
// pushCString() copies the string into the call.
const auto length = client.getManual<std::size_t (*)(const char*)>(
    "length",
    [](rpc::ManualCall<std::size_t>& call, const char* const text) { return call.invoke(call.pushCString(text)); });
```

<!-- snippet: tests/docs/sharp_bits.cpp#c-string-server -->
```cpp
// The string lies in the data of the call; currentCString() checks that it ends there.
std::size_t length(const rpc::RemoteStackAddress<char> text)
{
    return std::strlen(rpc::currentCString(text));
}
```

[Pass a buffer](guides/pass-buffers.md) shows the other ways and
[why the two signatures match](guides/pass-buffers.md#pass-an-input-buffer), and a callback copies the strings that its
stub set names in `CopyCString` ([callbacks](guides/callbacks.md#copy-pointer-arguments)).

## 2. A pointer means the same in both processes only inside the shared heap

<!-- test: DocSharpBits.HeapPointerReachesTheClient -->
<!-- test: MultiprocessSharedHeap.ExchangesRawPointersAllocatedByBothProcesses -->

<!-- snippet: tests/docs/sharp_bits.cpp#pointer-trap -->
```cpp
// The server binds const char* name() { return "server"; }, which returns an address in the server.
const char* const name = client.get<const char* (*)()>("name")();
std::puts(name);
```

`puts()` reads the client's memory at an address of the server. Each process maps its memory where it chooses, except a
shared heap, which every process that opens it maps at one address
([payload model](concepts/payload-model.md#why-a-fixed-address)). Put the data in the heap:

<!-- snippet: tests/docs/sharp_bits.cpp#pointer-server -->
```cpp
// The string lies in gHeap, the server's ServerHeap, at the same address in every process that maps the heap.
char* name()
{
    char* const text = static_cast<char*>(gHeap->malloc(sizeof "server"));
    if (text != nullptr)
    {
        std::memcpy(text, "server", sizeof "server");
    }
    return text;
}
```

The receiver checks that the pointer lies in the heap with `SharedHeap::contains()`, or in a callback handler with
`CallbackCall::resolve()` ([shared heap](guides/shared-heap.md#pass-the-pointer)).

## 3. mpcabi does not check what you receive

<!-- test: DocSharpBits.HandleTableRefusesUnknownClosedAndForeignIds -->
<!-- test: VectorMathExample.UnknownClosedAndForeignFilesFailWhileTheServerKeepsServing -->

<!-- snippet: tests/docs/sharp_bits.cpp#handle-trap -->
```cpp
// Whatever pointer a client sends reaches delete: one that it made up, or one that it closed already.
void close_session(Session* const session)
{
    delete session;
}
```

A client can send any pointer: `delete` then frees memory that the server never allocated, or frees a session twice.
mpcabi checks its own metadata, never your arguments ([trust model](../SECURITY.md#trust-model)). Hand out ids and look
them up:

<!-- snippet: tests/docs/sharp_bits.cpp#handle-fix -->
```cpp
// Sessions by id, each with the connection that opened it. Ids start at 1 and are never reused.
std::mutex gMutex;
std::map<std::uint64_t, std::pair<rpc::ConnectionId, std::unique_ptr<Session>>> gSessions;
std::uint64_t gNextId = 1U;

std::uint64_t open_session()
{
    const std::lock_guard<std::mutex> lock{gMutex};
    gSessions.emplace(gNextId, std::make_pair(rpc::currentConnection(), std::make_unique<Session>()));
    return gNextId++;
}

// False for an id that this server never gave the calling connection, or that it closed.
bool close_session(const std::uint64_t id)
{
    const std::lock_guard<std::mutex> lock{gMutex};
    const auto found = gSessions.find(id);
    if ((found == gSessions.end()) || (found->second.first != rpc::currentConnection()))
    {
        return false;
    }
    gSessions.erase(found);
    return true;
}
```

[Pass handles as ids](guides/wrap-a-c-api.md#pass-handles-as-ids) also closes what a client left open.

## 4. A call waits without a timeout

<!-- test: DocSharpBits.TimeoutEndsACallAndClosesTheClient -->
<!-- test: DocSharpBits.CloseEndsACallInProgress -->
<!-- test: TransportLifecycle.CloseFromAnotherThreadFailsABlockedCall -->

<!-- snippet: tests/docs/sharp_bits.cpp#wait-trap -->
```cpp
// Returns once job() returned in the server, however long that takes.
client.get<void (*)()>("job")();
```

By default a call has no time limit: the handshake timeout covers only connecting and the setup of a thread's link.
Only the server's death or the connection's close ends the wait early; mpcabi notices a peer that died, not one that
hangs. Give the pointer a timeout, from 1 ms to 1 h, when you get it ([threading](concepts/threading.md#timeouts)):

<!-- snippet: tests/docs/sharp_bits.cpp#wait-timeout -->
```cpp
// A call of job() that waits longer than 500 ms fails with TransportError (Timeout) and closes the Client.
const auto job = client.get<void (*)()>("job", std::chrono::milliseconds{500});
```

A call past its timeout closes the whole `Client`, so every later call through it fails, and the server function runs
on:

<!-- message -->
```text
the call of <function> got no reply within its timeout of <number> ms; its outcome is unknown and the Client is closed
```

To give up on a call through a pointer without a timeout, close the `Client` from another thread:

<!-- snippet: tests/docs/sharp_bits.cpp#wait-fix -->
```cpp
// Another thread gives up on the call: close() makes it fail at once.
client.close();
```

The call then fails with `TransportError` (`Closed`):

<!-- message -->
```text
the connection closed during the <call of function>; its outcome is unknown
```

## 5. A `TransportError` during a call leaves the outcome unknown

<!-- test: DocSharpBits.CallThatFailedDuringItsRunMayHaveRun -->
<!-- test: TransportMultiprocess.BlockedCallFailsWhenTheServerIsKilledAndNotReaped -->

<!-- snippet: tests/docs/sharp_bits.cpp#unknown-trap -->
```cpp
try
{
    client.get<long long (*)(long long)>("deposit")(100);
}
catch (const rpc::TransportError&)
{
    // The first deposit may have happened: this one can count it twice.
    client = rpc::connect(endpoint);
    client.get<long long (*)(long long)>("deposit")(100);
}
```

After the message of [sharp bit 4](#4-a-call-waits-without-a-timeout), the server function may have run in full, in
part or not at all: it goes on after the client gave up, and a server that died may have died anywhere in it. Other
messages say that it did not run, such as `the connection closed before the call of deposit was sent` and
`the call of deposit was refused: the server is stopping`. Make a repeat harmless:

<!-- snippet: tests/docs/sharp_bits.cpp#unknown-fix -->
```cpp
// The client numbers each request and repeats a failed one with its number; the server applies a number once.
std::mutex gMutex;
std::set<std::uint64_t> gApplied;
long long gBalance = 0;

long long deposit(const std::uint64_t request, const long long amount)
{
    const std::lock_guard<std::mutex> lock{gMutex};
    if (gApplied.insert(request).second)
    {
        gBalance += amount;
    }
    return gBalance;
}
```

<!-- snippet: tests/docs/sharp_bits.cpp#unknown-client -->
```cpp
// A repeat of request 7, as after a TransportError, returns the balance without adding 100 again.
const auto deposit = client.get<long long (*)(std::uint64_t, long long)>("deposit");
const long long first = deposit(7U, 100);
const long long repeated = deposit(7U, 100);
```

## 6. Exception types do not cross processes

<!-- test: DocSharpBits.ServerExceptionArrivesAsRemoteError -->
<!-- test: RpcErrors.RemoteThrowCarriesItsText -->

<!-- snippet: tests/docs/sharp_bits.cpp#exception-trap -->
```cpp
try
{
    at(7);
}
catch (const std::out_of_range& error)
{
    std::fprintf(stderr, "%s\n", error.what()); // never runs: the client gets rpc::RemoteError
}
```

The server's `at()` threw `std::out_of_range`, but the client gets `RemoteError` (`Remote`), which keeps only the
text:

<!-- message -->
```text
the <call of function> failed on the peer: <what() of the exception>
```

Return a status instead, and throw the exception again on the client
([wrap a library](guides/wrap-a-c-api.md#return-statuses-across-processes)):

<!-- snippet: tests/docs/sharp_bits.cpp#exception-fix -->
```cpp
// The server catches the exception and returns a status, from which the client can throw it again.
struct Found final
{
    std::int32_t status; // 0: found, 1: out of range
    std::int32_t value;
};

Found find(const std::size_t index) noexcept
{
    try
    {
        return Found{0, at(index)};
    }
    catch (const std::out_of_range&)
    {
        return Found{1, 0};
    }
}
```

## 7. Only the shape of a signature is checked

<!-- test: DocSharpBits.SignatureFingerprintIgnoresSignedness -->
<!-- test: RpcFingerprints.IntAgainstFloatNamesTheFunction -->

<!-- snippet: tests/docs/sharp_bits.cpp#shape-trap -->
```cpp
// Signed on the client, unsigned on the server: the server accepts the call.
const auto signedHalf = client.get<std::int32_t (*)(std::int32_t)>("half");
const std::int32_t result = signedHalf(-2); // 2147483647: the server read 4294967294
```

The server binds `std::uint32_t half(std::uint32_t)`. A call carries a fingerprint of the parameter count and, for the
result and each parameter, its transfer kind, size, alignment, and whether it is a pointer, a function pointer or a
floating-point type. Signedness and pointee types are not in it: `const char*` against `const int*` passes too, while
`int` against `float` fails. Declare each signature once, in a header that both sides include:

<!-- snippet: tests/docs/sharp_bits.cpp#shape-header -->
```cpp
// In a header that the server and the client include.
using Half = std::uint32_t (*)(std::uint32_t);
```

<!-- snippet: tests/docs/sharp_bits.cpp#shape-fix -->
```cpp
// Compiles only when half() has the type Half.
functions.bind("half", static_cast<Half>(&half));
```

The client then calls `client.get<Half>("half")`.

## 8. Callbacks run on other threads

<!-- test: DocSharpBits.HandlerRunsOnTheWaitingThreadOrOnAThreadOfTheClient -->
<!-- test: RpcCallbacks.KeptPointerRunsOnACallbackThreadInFiringOrder -->

<!-- snippet: tests/docs/sharp_bits.cpp#callback-threads-trap -->
```cpp
// When the server calls the handler later, it runs on another thread, while this one reads `seen`.
std::vector<int> seen;
const rpc::CallbackGuard<Tick> tick = client.registerCallbackWithGuard<Tick>(
    "Tick", [&seen](rpc::CallbackCall&, const int number) { seen.push_back(number); });
client.get<void (*)(Tick)>("keep")(tick.get());
std::printf("%zu\n", seen.size());
```

A handler runs on the client thread whose call the firing server thread serves. A callback that the server fires
outside such a call runs on a thread of the `Client`, one per firing server thread, so handlers can run on several
threads at once ([threading](concepts/threading.md#callbacks)). Synchronize what a handler shares:

<!-- snippet: tests/docs/sharp_bits.cpp#callback-threads-fix -->
```cpp
// The handler takes a lock, since it may run on another thread than this one.
std::mutex seenMutex;
std::map<int, std::thread::id> seen;
const auto handler = [&seenMutex, &seen](rpc::CallbackCall&, const int number)
{
    const std::lock_guard<std::mutex> lock{seenMutex};
    seen[number] = std::this_thread::get_id();
};
const rpc::CallbackGuard<Tick> tick = client.registerCallbackWithGuard<Tick>("Tick", handler);
client.get<void (*)(Tick)>("tick_now")(tick.get()); // the handler runs on this thread
client.get<void (*)(Tick)>("keep")(tick.get());
```

## 9. Kept pointers can reach another connection

<!-- test: DocSharpBits.ReleasedStubReachesTheNextRegistration -->
<!-- test: RpcTrampolines.PoolOfASignatureFillsUpAndReusesTheSlotFreedFirst -->

A server that keeps a callback pointer after its registration ended calls whoever registers next: once
`onCallbackReleased` or `onDisconnect` returned and every stub of the type was used, a registration gets the oldest
freed stub. Likewise, a `get()` pointer fails with `TransportError` (`Closed`) once its `Client` closed, until the
module has used all `MPCABI_MAX_FUNCTION_COUNT` pointers of its signature: a later `get()` of any `Client` then takes
over the oldest freed one, which calls the new function. Forget a callback pointer when a hook reports it:

<!-- snippet: tests/docs/sharp_bits.cpp#reuse-fix -->
```cpp
// Forgets a pointer that a hook reports, which a later registration may get.
void forget(const rpc::ReleasedCallback& released)
{
    const std::lock_guard<std::mutex> lock{gMutex};
    if (released.is(gKept))
    {
        gKept = nullptr;
    }
}

rpc::ServerOptions serverOptions()
{
    rpc::ServerOptions options{};
    options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<Event, 1>{"Event"}};
    options.onCallbackReleased = [](rpc::ConnectionId, const rpc::ReleasedCallback& released)
    { forget(released); };
    options.onDisconnect =
        [](rpc::ConnectionId, const rpc::ReleasedCallback* const released, const std::size_t count)
    {
        for (std::size_t index = 0U; index < count; ++index)
        {
            forget(released[index]);
        }
    };
    return options;
}
```

Copy the kept pointer under that lock, release the lock, then call the copy, as `report()` in the
[callbacks guide](guides/callbacks.md#keep-it-and-fire-it-later) does. The hooks run on the connection's watcher
thread, and no new link of the connection starts while one runs. A server thread's first callback outside a call of
that client needs a new link, so a hook that waits for a lock that the firing thread holds stalls that callback until
`ServerOptions::handshakeTimeout`. A copy called after the hook returned can still reach the next registration.

Drop the `get()` pointers of a `Client` when you close it.

## 10. A handler that calls the server through another `Client` can deadlock

<!-- test: DocSharpBits.HandlerCallsTheServerThroughTheSameClient -->
<!-- test: TransportNesting.NestedRequestRunsOnTheWaitingThread -->

<!-- snippet: tests/docs/sharp_bits.cpp#reentry-server -->
```cpp
// The server wraps a library that is not thread-safe: each function holds gLibrary while it calls the library.
// The library lets its callback call it again, so the lock is recursive.
std::recursive_mutex gLibrary;

int lookup()
{
    const std::lock_guard<std::recursive_mutex> lock{gLibrary};
    return 42; // stands for a library call
}

void update(const Notify notify)
{
    const std::lock_guard<std::recursive_mutex> lock{gLibrary};
    notify(1); // stands for a library call that calls notify before it returns
}
```

<!-- snippet: tests/docs/sharp_bits.cpp#reentry-trap -->
```cpp
// other is a second Client of the same server, which another part of the program opened.
const auto lookup = other.get<int (*)()>("lookup");
const rpc::CallbackGuard<Notify> notify = client.registerCallbackWithGuard<Notify>(
    "Notify", [lookup](rpc::CallbackCall&, short) { static_cast<void>(lookup()); });
client.get<void (*)(Notify)>("update")(notify.get()); // never returns
```

Each `Client` is a connection with server threads of its own. A call through `client` from the handler runs on the
server thread that waits in `update()` and holds `gLibrary` already, as a local callback's call runs on the thread that
called the library ([threading](concepts/threading.md#thread-map)). A call through `other` runs on another server
thread, where `lookup()` waits for `gLibrary`, which `update()` holds until the handler returns. Call the server
through the `Client` that registered the callback:

<!-- snippet: tests/docs/sharp_bits.cpp#reentry-fix -->
```cpp
int found = 0;
// The handler calls through client, which registered it.
const auto lookup = client.get<int (*)()>("lookup");
const rpc::CallbackGuard<Notify> notify = client.registerCallbackWithGuard<Notify>(
    "Notify", [lookup, &found](rpc::CallbackCall&, short) { found = lookup(); });
client.get<void (*)(Notify)>("update")(notify.get());
```

A server function that releases its locks before it calls back, as `report()` in the
[callbacks guide](guides/callbacks.md#keep-it-and-fire-it-later) does, avoids this deadlock.

## 11. Each calling thread takes a link and a server thread

<!-- test: DocSharpBits.LinkLimitHoldsUntilAThreadReleasesItsLink -->
<!-- test: RpcThreads.LinkLimitHoldsUntilAThreadReleasesItsLink -->

A thread's first call through a `Client` sets up a link and a server thread, which last until the thread exits. Once
`ServerOptions::maxLinksPerConnection` threads (256 by default) hold links, the first call of one more thread fails with
`RpcError` (`Exhausted`):

<!-- message -->
```text
link limit reached: maxLinksPerConnection = <number> (ServerOptions::maxLinksPerConnection)
```

The threads of a pool keep their links as long as they live
([threading](concepts/threading.md#links-lifetime-and-limit)). Release a thread's link once it stops calling:

<!-- snippet: tests/docs/sharp_bits.cpp#links-fix -->
```cpp
// This thread makes no more calls: its link and its server thread end.
client.releaseCurrentThread();
```

## 12. Close clients and destroy servers outside `DllMain`, DLL static destructors and handler locks

<!-- test: DocSharpBits.CloseWaitsForARunningHandler -->
<!-- test: RpcTeardown.NoHandlerCallStartsOnceUnregisterReturned -->
<!-- test: MultiprocessRpc.NamespaceScopeClientLetsMainReturn -->

<!-- snippet: tests/docs/sharp_bits.cpp#handler-lock-trap -->
```cpp
// A running handler waits for stateMutex, and close() waits for the handler.
const std::lock_guard<std::mutex> lock{stateMutex};
client.close();
```

`close()` waits for the handlers that run on threads of the `Client`, and the destructor of a `Server` for the server
functions that run, both without a timeout: one that waits for a lock you hold never returns. `unregisterCallback()`,
and a `CallbackGuard` that you reset or destroy, wait in the same way for the calls of their handler on other threads.
In `DllMain` and in the static destructors of a DLL, Windows holds the loader lock, which a new thread needs, so a close
or stop during which a library thread must start waits forever. A `Client` at namespace scope of an executable closes
after `main()` returns. Release the lock first, and close the clients of a DLL before it unloads
([shutdown](guides/shutdown.md#prepare-a-module-for-unloading)).

## 13. `fork()` without exec while connected is not supported

<!-- test: DocSharpBits.ForkedChildCannotUseTheConnection -->
<!-- test: TransportMultiprocess.ForkChildCannotUseTheParentsConnection -->

A child that `fork()` made has none of mpcabi's threads. Its calls through the parent's `Client` fail at once with
`TransportError` (`Closed`), while the parent's connection goes on:

<!-- message -->
```text
the connection was created before fork; it is not usable in this process
```

The child cannot use the parent's heaps either. Fork before you connect or open a heap, or call `exec` in the child at
once ([damage](how-to-corrupt.md#forking-a-process-that-uses-mpcabi)).

## 14. One allocation fits in one segment, and only the owner grows the heap

<!-- test: DocSharpBits.MallocReturnsNullAndSaysWhy -->
<!-- test: SharedHeapApi.OpenerCannotGrowAndSaysWhy -->

<!-- snippet: tests/docs/sharp_bits.cpp#malloc-trap -->
```cpp
char* const block = static_cast<char*>(heap.malloc(size));
std::memcpy(block, data, size);
```

A block lies in one segment, so `malloc` returns null for a `size` above `maxAllocationBytes()` however much room the
heap has left. Only the owner adds segments, up to the heap's maximum: in another process, `malloc` returns null once no
segment has room. The last error says which, for example
`an allocation takes 1 to maxAllocationBytes() bytes, which a larger segmentBytes raises`
([fault mapping](concepts/fault-mapping.md#owner-only-growth-and-the-allocation-limit)). Check the result:

<!-- snippet: tests/docs/sharp_bits.cpp#malloc-fix -->
```cpp
// One allocation fits in one segment; past that, or once the heap is full, malloc returns null.
char* const block = static_cast<char*>(heap.malloc(size));
if (block == nullptr)
{
    std::fprintf(stderr, "%s\n", mpcabi::lastErrorMessage());
}
```

## 15. System calls on heap memory this process has not mapped yet

<!-- test: DocSharpBits.RefreshMapsTheSegmentsAddedSince -->
<!-- test: SharedHeapFaultMapping.SystemCallsSucceedOnLazySegmentsAfterRefresh -->

A segment that the owner added after this process opened the heap is mapped when this process first touches it,
through the fault backend, which sees only accesses from user code. A system call such as `write()` or `WriteFile()`
given such memory fails with `EFAULT`, or `ERROR_NOACCESS` on Windows; only the userfaultfd backend in its privileged
mode maps the segment there ([fault mapping](concepts/fault-mapping.md#first-touch-mapping)). Map the new segments
first:

<!-- snippet: tests/docs/sharp_bits.cpp#refresh-fix -->
```cpp
// Maps the segments that the owner added since this process mapped the heap.
if (!heap.refresh())
{
    std::fprintf(stderr, "%s\n", mpcabi::lastErrorMessage());
}
```

## Sharp bits covered in other pages

- A stop lets the calls in progress finish, so a server function that never returns keeps its server running, and one
  that runs nested in a callback on a thread of yours never returns from `~Server` or `run()`
  ([threading](concepts/threading.md#close-and-stop)).
- On Windows, closing a `Client` or stopping a `Server` in a `thread_local` destructor waits forever when a library
  thread must start meanwhile ([threading](concepts/threading.md#close-and-stop)).
- Connection hooks run on a watcher thread, which cannot make calls, and the new links of their connection wait while
  they run ([threading](concepts/threading.md#library-threads)).
- The stubs of a callback type serve every client of every server in the process, and one module declares each type
  ([callbacks](guides/callbacks.md#add-a-callbackstubset-on-the-server)).
- A callback stub is an address in the server: pass it, never call it in the client
  ([callbacks](guides/callbacks.md#register-with-a-guard)).
- A `ManualCall` serves only the thread that made it, and keeps its function name by pointer
  ([pass buffers](guides/pass-buffers.md#call-by-name-with-manualcall)).
- A POSIX signal handler must not touch a heap segment that this process may not have mapped yet
  ([fault mapping](concepts/fault-mapping.md#requirements-and-limits)).
- Once a heap's owner closes it, another process keeps the segments that it mapped: call `refresh()` there first to
  keep them all ([C API](reference/c-api.md#thread-safety-and-handle-ownership)).
- A heap's name stays in use while a process has the heap open on Windows, and after its owner crashed on Linux until
  you remove `/dev/shm/<name>.heap.*` ([shared heap](guides/shared-heap.md#recreate-the-heap-after-its-owner-died)).
- Peers must come from one release, built with the same limits ([damage](how-to-corrupt.md#mixing-builds)).
- In a container, the userfaultfd backend can be refused
  ([fault mapping](concepts/fault-mapping.md#the-backends-and-choosing-one)).
- On Linux, systemd-logind removes the endpoints and heaps of a user when the user's last login session ends, unless
  `RemoveIPC=no` is set ([damage](how-to-corrupt.md#removing-names-that-are-in-use)).
- The first heap that a process creates or opens installs a fault backend for the whole process, such as a SIGSEGV or
  vectored exception handler ([FAQ](faq.md#does-mpcabi-install-signal-or-exception-handlers)).

## Report a missing sharp bit

If mpcabi surprised you in a way not listed here, [open an issue](https://github.com/fplu/mpcabi/issues) with the code
and what it did.
