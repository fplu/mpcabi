# How to receive callbacks from the server

The code comes from [tests/docs/callbacks.cpp](../../tests/docs/callbacks.cpp), and the
[C++ API](../reference/api.md#callbacks) lists the callback types and functions.

## Declare the type in the shared header

<!-- snippet: tests/docs/callbacks.cpp#declare -->
```cpp
// In a header that the server and the client include.
using OnStatus = void (*)(int percent, const char* text);
```

Both sides use the type under one wire name, here `"OnStatus"`. Declare its stub sets in one module of the server
process: the first `Server` that binds the type fixes its name and `CopyCString` list for the life of the process, and a
later binding with another name, list or module fails with `CallbackError` (`InvalidArgument`)
([troubleshooting](../troubleshooting.md#callback-registration)).

## Add a `CallbackStubSet` on the server

<!-- snippet: tests/docs/callbacks.cpp#stub-set -->
```cpp
// Up to 4 OnStatus registrations at once, from all clients of every Server of this process. The string of
// parameter 1 travels with a copy.
rpc::ServerOptions options{};
options.callbackStubs =
    rpc::CallbackStubs{rpc::CallbackStubSet<OnStatus, 4>{"OnStatus", rpc::CopyCString<1>{}}};
```

A registration takes a stub, a function in the server that runs its handler. Every `Server` of the process shares the
stubs of a type, so the type is process-wide
([architecture](../concepts/architecture.md#function-pointers-and-callback-stubs)). The size of the set, at most
`MPCABI_MAX_CALLBACK_SLOT_COUNT` ([limits](../reference/limits.md#build-time-limits)), bounds the registrations of the
type at once across every connection of every `Server` in the process; one more fails with `CallbackError`
(`Exhausted`). When several sets bind the type, the largest size applies.

## Register with a guard

<!-- snippet: tests/docs/callbacks.cpp#register -->
```cpp
// copyCString() reads the copy of the string: `text` holds an address in the server.
rpc::CallbackGuard<OnStatus> onStatus = client.registerCallbackWithGuard<OnStatus>(
    "OnStatus", [&lines](rpc::CallbackCall& call, const int percent, const char* const text)
    { lines.add(std::to_string(percent) + "% " + call.copyCString(text)); });
```

The guard's `get()` is the stub of this registration, an address in the server: pass it, never call it. The registration
lasts until the guard is reset or destroyed. `registerCallback()` returns the stub alone, which `unregisterCallback()`
releases. A handler can also stand for a function of the caller, which a call then sends as the stub
([wrap a library](wrap-a-c-api.md#receive-callbacks)).

## Pass the pointer in a call

<!-- snippet: tests/docs/callbacks.cpp#run-job -->
```cpp
// Calls the client's handler twice; each call returns once the handler returned.
void run_job(const OnStatus onStatus)
{
    onStatus(50, "half");
    onStatus(100, "done");
}
```

<!-- snippet: tests/docs/callbacks.cpp#pass -->
```cpp
client.get<void (*)(OnStatus)>("run_job")(onStatus.get()); // the handler runs on this thread
```

When the server thread that serves a call calls a stub of the same client, the handler runs on the client thread that
waits in that call ([threading](../concepts/threading.md#thread-map)).

## Keep it and fire it later

<!-- snippet: tests/docs/callbacks.cpp#keep -->
```cpp
std::mutex gMutex;
OnStatus gWatcher = nullptr;

// Keeps the client's pointer for later.
void watch(const OnStatus onStatus)
{
    const std::lock_guard<std::mutex> lock{gMutex};
    gWatcher = onStatus;
}

// Runs on any thread of the server and waits for the handler. It copies the pointer under the lock that the
// release hooks take, and calls the copy after releasing the lock.
void report(const int percent, const char* const text)
{
    OnStatus watcher = nullptr;
    {
        const std::lock_guard<std::mutex> lock{gMutex};
        watcher = gWatcher;
    }
    if (watcher != nullptr)
    {
        watcher(percent, text);
    }
}
```

<!-- snippet: tests/docs/callbacks.cpp#watch -->
```cpp
client.get<void (*)(OnStatus)>("watch")(onStatus.get());
```

A stub called outside a call of its client runs the handler on a thread of the `Client`, one per server thread that
calls. A call that fails sets the last error, `Remote` when the handler threw and `Closed` once the registration ended,
writes the `FailureValue` of its out-parameters and returns `CallbackPolicy<T>::onFailure()`
([errors](../reference/errors.md#report-failures-through-the-c-prototype)).

## Release it and purge stored pointers

<!-- snippet: tests/docs/callbacks.cpp#release -->
```cpp
onStatus.reset(); // also what the destructor does; the server's onCallbackReleased reports the pointer
```

The reset waits for the handler's calls on other threads, so never reset a guard while holding a lock that the handler
takes. `Client::close()` ends every registration. The server's `ServerOptions::onCallbackReleased` and `onDisconnect`
report the pointers, and no registration gets one before the hook returns: forget them there, under the lock of
`report()`, as [sharp bit 8](../sharp-bits.md#8-kept-pointers-can-reach-another-connection) shows.

## Copy pointer arguments

A pointer argument reaches the handler as the server's address. `CopyCString<1>` in the stub set sends the string of
parameter 1 with the call, and `copyCString()` returns that copy, valid until the handler returns. For a pointer into a
shared heap that both processes map, `CallbackCall::resolve()` checks that it lies in the heap
([wrap a library](wrap-a-c-api.md#receive-callbacks)); `raw()` returns a pointer unchecked, when the handler knows
that it is valid in the client. The handler checks what they hold ([trust model](../../SECURITY.md#trust-model)).
