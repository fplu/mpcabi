# Errors

## Error contract

- A C++ entry point that can throw throws `rpc::RpcError` or one of its subclasses in the RPC layer, and `heap::HeapError`
  in the heap layer. `code()` gives the failure as a `LastErrorCode`, and running out of memory is `Exhausted`.
- A `noexcept` entry point records the code and a message as the thread's last error, and returns a failure value:
  `malloc` and `calloc` of a heap return null, `refresh` returns false, a call through a `noexcept` function pointer and
  a server's callback stub return the [policy value](#handler-exceptions-and-the-policy-value).
- A C function returns an `mpcabi_status`, except `mpcabi_heap_malloc()` and `mpcabi_heap_calloc()`, which return NULL;
  on failure it records the last error and leaves NULL or 0 in its `out_` parameters ([C API](c-api.md)).
- C statuses and C++ codes are one set with equal values. Treat a code you do not know as a failure: a later release may
  add codes ([compatibility](compatibility.md#error-codes)).
- Branch on the code. The message names the object (endpoint, heap, function, option or system call) for people, and
  may change in any release.

## Exception hierarchy

| Exception | Derives from | Thrown when |
|---|---|---|
| `rpc::RpcError` | `std::runtime_error` | an RPC entry point fails; the four classes below narrow it |
| `rpc::StackError` | `rpc::RpcError` | the arguments, the pushed data or the result do not fit the stack, or a read lies outside it |
| `rpc::CallbackError` | `rpc::RpcError` | a callback type, stub set or registration is refused |
| `rpc::TransportError` | `rpc::RpcError` | the connection ended (`Closed`), a setup step timed out (`Timeout`), or the peers do not match (`ProtocolMismatch`) |
| `rpc::RemoteError` | `rpc::RpcError` | the peer's function or handler threw (`Remote`), or the peer refused a request at its nesting limit (`Exhausted`) |
| `heap::HeapError` | `std::runtime_error` | a `ServerHeap` or `ClientHeap` cannot be created or opened |
| `os::Error` | `std::runtime_error` | a call of the os layer fails; `kind()` and `nativeCode()`, the `errno` or `GetLastError()` value, say why |
| `thread::SharedSyncError` | `std::runtime_error` | a mutex or an event of the os and thread layers cannot be created or opened |

The RPC and heap layers throw only their own exceptions: they give a failure of the os or thread layer a code of the
set, `OsError` for a failed system call.

## Handler exceptions and the policy value

An exception that a server function throws reaches the caller as `RemoteError` (`Remote`), whose message ends with the
exception's text, cut at 255 bytes; its type stays in the server
([sharp bit 6](../sharp-bits.md#6-exception-types-do-not-cross-processes)). When a client's callback handler throws,
the server's call of the stub fails the same way, but a stub never throws: it returns the policy value with the last
error `Remote`, as a call through a `noexcept` function pointer does on any failure.

The policy value is `CallbackPolicy<T>::onFailure(code, message)` of the pointer's type `T`, called after the last
error is recorded. By default it returns a value-initialized result: 0, null, false, or nothing for `void`.

## Last error in C++ and C

| C++ | C | Gives |
|---|---|---|
| `mpcabi::lastErrorCode()` | `mpcabi_last_error_code()` | the code of the last failure on this thread; `None` when there was none |
| `mpcabi::lastErrorMessage()` | `mpcabi_last_error_message()` | its message, at most 255 bytes; "" with `None` |
| `mpcabi::clearLastError()` | `mpcabi_last_error_clear()` | resets both |

Each thread has one last error, which both APIs read. A failure replaces it, a success leaves it, and the message stays
valid until the next failure or clear on that thread. Clear it before a call whose failure value a success can also
return. After an exception, read `code()` and `what()` instead.

## What to do per code

| Code | C status | Value | Means | What to do |
|---|---|---|---|---|
| `None` | `mpcabi_status_ok` | 0 | No failure since the thread started or the last clear. | Nothing. |
| `InvalidArgument` | `mpcabi_status_invalid_argument` | 1 | An argument, option or handle is out of range, a pointer lies outside the heap or was freed already, or a callback is not registered. | Fix the call; the message names the argument or field ([troubleshooting](../troubleshooting.md#refused-option)). |
| `Timeout` | `mpcabi_status_timeout` | 2 | No server answered within `handshakeTimeout`, a link was not set up in time, or a heap's owner was still creating it. | Start the server first or raise the timeout, and check the endpoint name and namespace ([troubleshooting](../troubleshooting.md#connect-timeout)). |
| `InvalidName` | `mpcabi_status_invalid_name` | 3 | A name is null, too long or reserved, has characters outside `[A-Za-z0-9._-]`, or names a function that the server did not bind. | Fix the name ([limits](limits.md#name-limits)); bind every function before you build the `Server` ([sharp bit 8](../sharp-bits.md#8-bind-every-function-before-you-build-the-server)). |
| `ProtocolMismatch` | `mpcabi_status_protocol_mismatch` | 4 | The processes differ in release, limits, data model or the signature of a call, or mpcabi data in shared memory failed a check. | Build every process from one release with the same limits and one shared header; recreate a heap whose data failed a check ([troubleshooting](../troubleshooting.md#protocol-mismatch)). |
| `Exhausted` | `mpcabi_status_exhausted` | 5 | A limit, the stack, the heap, memory or a thread ran out; the message names a limit that an option sets. | Free resources or retry later, or raise the limit ([troubleshooting](../troubleshooting.md#limit)). |
| `OsError` | `mpcabi_status_os_error` | 6 | A system call failed; the message names the object, the call and the error number. | Check names, permissions and free shared memory ([troubleshooting](../troubleshooting.md#system-call)). |
| `RuntimeError` | `mpcabi_status_runtime_error` | 7 | A failure that no other code describes, such as a call from a watcher thread or after the thread's mpcabi state ended. | Read the message, which states the rule ([troubleshooting](../troubleshooting.md)). |
| `Abandoned` | `mpcabi_status_abandoned` | 8 | A process died while it held a heap in a state that could not be recovered, or the heap was retired. | Create the heap again ([shared heap](../guides/shared-heap.md#recreate-the-heap-after-its-owner-died)). |
| `Closed` | `mpcabi_status_closed` | 9 | The peer died or closed the connection, the server is stopping, or this side closed the `Client`. | Connect again; repeat a call that was in progress only if running it twice is safe ([sharp bit 5](../sharp-bits.md#5-a-transporterror-during-a-call-leaves-the-outcome-unknown)). |
| `Remote` | `mpcabi_status_remote_error` | 10 | A server function or a callback handler threw; the message carries its text. | Return statuses across the boundary and rebuild exceptions ([wrap a C library](../guides/wrap-a-c-api.md#return-statuses-at-the-c-boundary)). |

## Policy customization

Specialize `CallbackPolicy` in namespace `mpcabi::rpc` for a pointer type whose failure value must differ from every
result, with a `static` and `noexcept` `onFailure` ([tests/test_rpc_snippets.cpp](../../tests/test_rpc_snippets.cpp)):

<!-- snippet: tests/test_rpc_snippets.cpp#policy -->
```cpp
namespace
{
    using Status = int (*)(int) noexcept;
} // namespace

namespace mpcabi::rpc
{
    // A failed call through a Status pointer returns -1, which its callers read as an error.
    template <>
    struct CallbackPolicy<Status>
    {
        static int onFailure(LastErrorCode /*code*/, const char* /*message*/) noexcept
        {
            return -1;
        }
    };
} // namespace mpcabi::rpc
```
