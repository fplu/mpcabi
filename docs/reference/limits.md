# Limits

## Build-time limits

Set a limit when you configure mpcabi, such as `-DMPCABI_MAX_FUNCTION_COUNT=512`; configure stops on a value outside
its range. The limits select the inline namespace of the C++ API, so modules built with other values do not link
together, and a file that defines one of these macros with another value stops with `#error`
([troubleshooting](../troubleshooting.md#build)). Processes compare the limits of the last column when they connect or
open a heap, and fail with `ProtocolMismatch` naming the option.

| Option | Default | Range | Bounds | Compared at |
|---|---|---|---|---|
| `MPCABI_MAX_FUNCTION_COUNT` | 256 | 1..65535 | functions per `FunctionCollection`; `get<T>()` pointers of one signature in one module, for all clients | no |
| `MPCABI_MAX_CALLBACK_TYPE_COUNT` | 64 | 1..4096 | callback types per `FunctionCollection` and per `Client`, and bound by all servers of a process | no |
| `MPCABI_MAX_CALLBACK_SLOT_COUNT` | 64 | 1..4096 | `N` of `CallbackStubSet<T, N>`: registrations of one callback type at once in the process, for all clients | no |
| `MPCABI_MAX_CALLBACK_OBJECT_COUNT` | 256 | 1..65535 | registrations of one `Client` at once | no |
| `MPCABI_MAX_FRAME_DEPTH` | 64 | 2..1024 | requests nested on one link, the outermost counting 1 | no |
| `MPCABI_MAX_FUNCTION_NAME_BYTES` | 128 | 32..1024 | bytes of a function name, terminator included | connect |
| `MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES` | 512 | 32..4096 | bytes of a callback type name, terminator included | connect |
| `MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT` | 8 | 0..64 | strings that one callback call copies (`CopyCString`) | connect |
| `MPCABI_MAX_OBJECT_NAME_BYTES` | 128 | 32..200 | bytes of an endpoint or heap name, terminator included | connect, heap open |
| `MPCABI_MAX_HEAP_SEGMENT_COUNT` | 256 | 1..65535 | segments per heap | heap open |
| `MPCABI_MAX_FAULT_MAPPED_HEAPS` | 64 | 1..1024 | heaps open at once in one process | no |
| `MPCABI_MAX_STACK_BYTES` | 16777216 (16 MiB) | 4096..1073741824 | `ServerOptions::stackBytes`, and the server stack size that a client accepts; sizes no buffer | connect |
| `MPCABI_POSIX_PRIORITY_INHERITANCE` | 0 | 0..1 | [priority inheritance](#priority-inheritance); outside the inline namespace | no |

A source file that calls `get<T>()` holds `MPCABI_MAX_FUNCTION_COUNT` thunks of `T`
([architecture](../concepts/architecture.md#function-pointers-and-callback-stubs)). Above about 15000, MSVC needs
`/bigobj`, which the CMake targets pass to the code that links mpcabi.

## Runtime defaults

The option structs, set field by field, and the timeout of `Client::get()`. A value out of range makes `connect()`, the
`Server` constructor or `get()` throw `RpcError` (`InvalidArgument`) naming the field or the function.

| Field | Default | Range |
|---|---|---|
| `ConnectOptions::handshakeTimeout` | 10000 ms | at most 1 h; 0 or less fails each setup step at once |
| `ConnectOptions::livenessPeriod` | 1000 ms | 1 ms..1 h; Linux only |
| `timeout` of `Client::get()` | none: no time limit | 1 ms..1 h |
| `ServerOptions::stackBytes` | 65536 bytes | 1..`MPCABI_MAX_STACK_BYTES`, rounded up to a multiple of 64 |
| `ServerOptions::handshakeTimeout` | 10000 ms | at most 1 h; 0 or less fails each setup step at once |
| `ServerOptions::livenessPeriod` | 1000 ms | 1 ms..1 h |
| `ServerOptions::maxLinksPerConnection` | 256 | 1..65535, in each direction |
| `ServerOptions::maxResponderThreads` | 4096 | at least 1 |
| `ThreadOptions::stackBytes` | 0 (the platform default) | POSIX raises it to `PTHREAD_STACK_MIN` and whole pages; Windows takes at most 4294967295 |
| `ObjectAccess::objectNamespace` | `Local` | `Local` or `Global`; Windows only |
| `ObjectAccess::windowsSecurityDescriptor` | null (the creator's default DACL) | an SDDL string, copied |
| `ObjectAccess::posixMode` | 0600 | its low 12 bits, which the umask does not narrow |
| `SharedMemoryOptions::preallocate` | true | POSIX: allocates every page at creation, as Windows always does |
| `SharedMemoryOptions::keepDescriptor` | false | POSIX: keeps the descriptor open for `LivenessToken` and `PeerWatch` |
| `HeapOptions::fixedBaseAddress` | null (the system chooses) | owner: a multiple of `mpcabi_heap_base_alignment()`; opener: null or the owner's base |
| `HeapOptions::openTimeout` | 5000 ms | Windows openers only |
| `mpcabi_heap_options.struct_size` | the size given to `mpcabi_heap_options_init()` | 40..4096; bytes past the 40 that 0.1.0 knows must be 0 |
| `mpcabi_heap_options.fixed_base_address` | 0 | as `HeapOptions::fixedBaseAddress` |
| `mpcabi_heap_options.windows_security_descriptor` | null | as `ObjectAccess::windowsSecurityDescriptor`; create only |
| `mpcabi_heap_options.windows_global_namespace` | 0 | 0 or 1 |
| `mpcabi_heap_options.posix_mode` | 0600 | at most 07777; create only |
| `mpcabi_heap_options.open_timeout_ms` | 5000 | Windows openers only |
| `mpcabi_heap_options.reserved` | 0 | 0 only |

The other fields default to null, empty or a default-constructed struct: `ConnectOptions::access` and `threadOptions`;
`ServerOptions::callbackStubs`, `threadOptions`, `access`, `onConnect`, `onDisconnect` and `onCallbackReleased`;
`ThreadOptions::onStart`, `onExit` and `user`; `HeapOptions::access`; `SharedMemoryOptions::access`.

With `MPCABI_MAX_STACK_BYTES` below 65536, `ServerOptions::stackBytes` defaults to that limit rounded down to a multiple
of 64.

## Name limits

| Name | Length and characters |
|---|---|
| Endpoint, heap | 1 to `MPCABI_MAX_OBJECT_NAME_BYTES` - 1 characters (127) from `[A-Za-z0-9._-]` |
| Function | up to `MPCABI_MAX_FUNCTION_NAME_BYTES` - 1 bytes (127), not starting with `__mpcabi_` |
| Callback type | up to `MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES` - 1 bytes (511) |

A longer name fails with `InvalidName`, never cut. The names of an endpoint's or a heap's objects add up to 29
characters to it (`os::MaxDerivedNameSuffixLength`), within `os::MaxSharedObjectNameBytes`, 157 bytes at the defaults.
`MPCABI_MAX_OBJECT_NAME_BYTES` stops at 200 so that every such name fits Linux `NAME_MAX` (255) and, after `Global\`
and the suffix of a Windows kernel object, `MAX_PATH` - 1 (259).

## Fixed limits

These bounds are not options.

| Limit | Value | Beyond it |
|---|---|---|
| Copy-backs of one call | 16 | the next one throws `StackError` (`Exhausted`) |
| Connects in progress on one endpoint (listener slots) | 64 | `connect()` throws `RpcError` (`Exhausted`) |
| Unregistrations queued on one connection | 256 | the next one waits for room |
| Text of a failure reply, such as a remote exception's | 255 bytes | cut |
| Message of the last error | 255 bytes | cut |
| Alignment of a value in a call | 64 bytes | does not compile |
| Connection ids, and link serials, of one server | 2^32 - 1 each | a new connection or link fails with `Exhausted` |

## Memory per link

A link maps `128 + 2 * (64 + H + 2 * stackBytes)` bytes, where `H` is the message header rounded up to 64 bytes: 1088
with the default limits, more with larger `MPCABI_MAX_FUNCTION_NAME_BYTES`, `MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES` or
`MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT`. At the default `ServerOptions::stackBytes` of 64 KiB, a link takes 264,576
bytes.

A connection has a control block of `576 + 128 * maxLinksPerConnection + 8192` bytes, 41,536 at the defaults, and one
link per client thread that calls and per server thread that calls back outside a call, up to
`ServerOptions::maxLinksPerConnection` of each. An endpoint's listener takes 4,288 bytes. The server creates them all,
in full ([architecture](../concepts/architecture.md#memory-per-connection-and-per-link)).

## Minimums for the tests and examples

With `MPCABI_BUILD_TESTS` or `MPCABI_BUILD_EXAMPLES` on, as at top level by default, configure stops when a limit is
below what the tests and examples need, the values of the `small-limits` preset:

| Option | Minimum |
|---|---|
| `MPCABI_MAX_FUNCTION_COUNT` | 16 |
| `MPCABI_MAX_CALLBACK_TYPE_COUNT` | 32 |
| `MPCABI_MAX_CALLBACK_SLOT_COUNT` | 8 |
| `MPCABI_MAX_CALLBACK_OBJECT_COUNT` | 9 |
| `MPCABI_MAX_FRAME_DEPTH` | 8 |
| `MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT` | 1 |
| `MPCABI_MAX_OBJECT_NAME_BYTES` | 59 |
| `MPCABI_MAX_HEAP_SEGMENT_COUNT` | 16 |
| `MPCABI_MAX_FAULT_MAPPED_HEAPS` | 3 |

The other limits work at the minimum of their range. Turn both options off to build the library with smaller values.

## Priority inheritance

With `MPCABI_POSIX_PRIORITY_INHERITANCE=1`, mpcabi's POSIX mutexes use `PTHREAD_PRIO_INHERIT` where the platform accepts
it, and plain mutexes elsewhere: the heap lock, which processes share, and the mutexes inside a process. A
priority-inheritance heap lock works only between processes of its creator's pid namespace, because the kernel finds
the owner of a contended one by thread id, which each pid namespace numbers differently. When `/proc/self/ns/pid` names
both pid namespaces, opening the heap from another one fails with `HeapError` (`RuntimeError`), or
`mpcabi_status_runtime_error`. When either is unknown, as without `/proc`, the open succeeds, and a contended lock can
then abort the process or hang. Windows ignores the option.
