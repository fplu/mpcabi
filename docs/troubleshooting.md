# Troubleshooting

In the messages, `<call>` stands for `call of <function>` or `callback of type <type>`, and `<os message>` for the text
of a failed system call ([system call](#system-call)).

| Symptom | Entries |
|---|---|
| `connect()` fails after the handshake timeout | [no listener answered](#connect-timeout), [no answer to the request](#connect-unanswered) |
| `connect()` fails at once | [slots busy](#listener-full), [server stopping](#server-stopping), [versions or limits differ](#protocol-mismatch), [name or option refused](#refused-option) |
| The `Server` constructor throws | [endpoint in use](#endpoint-in-use), [name or option refused](#refused-option), [callback types](#callback-registration) |
| A call throws | [signature](#signature-mismatch), [not bound](#not-bound), [failed on the peer](#remote-error), [connection closed](#closed), [timeout](#call-timeout), [limit](#limit), [thread exiting](#thread-exiting), [watcher thread](#watcher-call), [data of the call](#pushed-data) |
| A call never returns | [never returns](#hang) |
| A callback cannot be registered or read | [callbacks](#callback-registration) |
| Creating a heap fails | [sizes](#heap-size), [name in use](#heap-name-in-use), [`/dev/shm` full](#dev-shm-full), [fault backend](#fault-backend) |
| Opening a heap fails | [control object](#heap-open-failed), [window in use](#heap-window-in-use), [still being created](#heap-not-ready), [layout](#heap-layout), [fault backend](#fault-backend) |
| Heap `malloc` returns null | [malloc](#heap-malloc-null), [retired](#heap-retired) |
| Windows: access is denied | [sessions and accounts](#windows-access) |
| A message names a field of a shared object | [damaged objects](#peer-damage) |
| Threads, memory or handles run out | [resources](#resources) |
| Configure, the build or the link fails | [configure and compiler](#configure), [limit macros and link](#build), [static assertion](#static-assert) |
| A system call failed | [system call](#system-call) |

<a id="connect-timeout"></a>

## `no listener of endpoint <endpoint> answered within the handshake timeout: <failure>`

`TransportError` (`Timeout`) from `connect()`, which retried opening the server's listener until
`ConnectOptions::handshakeTimeout`, 10 s by default. Check `<failure>`, the last reason:

- The object does not exist (`errno 2`, or `error 2` on Windows):
  - no server runs on the endpoint: start it within the handshake timeout of the client, or raise the timeout;
  - the two sides spell the endpoint differently;
  - Windows: the server's objects are in another namespace or session; give `ConnectOptions::access` and
    `ServerOptions::access` the same `objectNamespace` ([permissions](guides/permissions.md#choose-the-namespace));
  - Linux: systemd-logind removed the server's objects when its user's last session ended (`RemoveIPC=yes`)
    ([damage](how-to-corrupt.md#removing-names-that-are-in-use)).
- Access is denied (`errno 13`, or `error 5`): let the client's account open the server's objects
  ([permissions](guides/permissions.md)).
- `the listener is not published`: the server was starting or stopping; retry.
- A field of the listener, such as `listener slotCount is <number>, not <number>`: another kind of object holds the
  name, or a process wrote into it ([damage](how-to-corrupt.md#writing-into-heap-or-connection-memory)).

<a id="connect-unanswered"></a>

## `the server of endpoint <endpoint> did not answer the connect request within the handshake timeout`

`TransportError` (`Timeout`): the listener exists, but the server did not take the request in time. Its process hangs,
is stopped in a debugger or is busy: check it, or raise `ConnectOptions::handshakeTimeout`. A thread's first call, or a
server thread's first callback, times out in the same way while its link is set up:

<!-- message -->
```text
the peer did not set up a <link kind> of endpoint <endpoint> within the handshake timeout (<options>::handshakeTimeout)
the creator of link <link name> abandoned it before this thread attached it
```

These mean that the server restarted or gave the connection up during the connect; connect again:

<!-- message -->
```text
the listener slot of endpoint <endpoint> was reclaimed while connecting
the listener of endpoint <endpoint> restarted while this client connected, until the handshake timeout
the server gave connection <control block name> up before this client attached
```

<a id="listener-full"></a>

## `all <number> listener slots of endpoint <endpoint> are busy; retry`

`RpcError` (`Exhausted`): 64 clients are connecting to the server at that moment, a limit that no option changes
([fixed limits](reference/limits.md#fixed-limits)). Each holds its slot until its connect ends, and a client that
hangs until it goes on or ends.

<a id="server-stopping"></a>

## `the server of endpoint <endpoint> is stopping`

`TransportError` (`Closed`) from `connect()` or from a thread's first call: the server stops. The calls of threads
that have a link fail with `the <call> was refused: the server is stopping`. Connect to the next server.

<a id="protocol-mismatch"></a>

## `protocol version: server <number>, client <number>`

`TransportError` (`ProtocolMismatch`) from `connect()`, after `listener <endpoint>.l: `: the peers come from releases
with different wire protocols. Peers of different releases, or built with different limits, also get these:

<!-- message -->
```text
<option>: server <number>, client <number>
the server of endpoint <endpoint> uses a stack size above this client's MPCABI_MAX_STACK_BYTES (<number>)
the data model of the server differs from this client's (ABI marker: server <number>, client <number>)
the request depth <number> exceeds MPCABI_MAX_FRAME_DEPTH = <number>
```

`<option>` names a limit, such as `MPCABI_MAX_OBJECT_NAME_BYTES`, that connect compares. The data model differs only
for a build of another kind than every supported one. The depth message comes in a `RemoteError` (`Exhausted`) when a
call nests deeper than a peer built with a smaller `MPCABI_MAX_FRAME_DEPTH` allows. Build every peer from one release
with the same limits ([damage](how-to-corrupt.md#mixing-builds)).

<a id="endpoint-in-use"></a>

## `endpoint <endpoint> is in use by a live server`

`RpcError` (`OsError`) from the `Server` constructor: another server serves the endpoint. Stop it, or choose another
endpoint. The next server takes over the listener of a server that died. The constructor also reports:

<!-- message -->
```text
endpoint object <listener object name> belongs to another user; remove it
endpoint object <listener object name> is unusable; remove it if no server is running (<failure>)
cannot create endpoint object <listener object name>: <os message>
cannot start the listener of endpoint <endpoint>: <os message>
```

The first two name the listener object `<endpoint>.l`, which a server of another account left, or which is no
listener: on Linux, remove `/dev/shm/<endpoint>.l` if no server runs; on Windows, the object goes with the last
process that has it open. The third means that no object holds the name and this process may not create one, such as
a `Global\` endpoint without `SeCreateGlobalPrivilege` ([access](#windows-access)). The fourth means that the system
refused the objects ([system call](#system-call)).

<a id="refused-option"></a>

## A name or an option is refused

`RpcError`, `CallbackError` or `HeapError` (`InvalidName` or `InvalidArgument`), or a C status, before anything is
created or waited for. The message names the rule:

<!-- message -->
```text
endpoint name is invalid: it needs 1 to <number> characters from [A-Za-z0-9._-] (MPCABI_MAX_OBJECT_NAME_BYTES)
shared heap name is invalid: it needs 1 to <number> characters from [A-Za-z0-9._-] (MPCABI_MAX_OBJECT_NAME_BYTES)
shared heap name is null
a function name must not be null
a function name must not be null and must be shorter than MPCABI_MAX_FUNCTION_NAME_BYTES = <number> bytes
function name "<first 32 bytes of the name>..." is not shorter than MPCABI_MAX_FUNCTION_NAME_BYTES = <number> bytes
cannot bind function "<function>": the prefix __mpcabi_ is reserved
cannot bind function "<function>": the pointer is null
function "<function>" is bound already
the timeout of function "<function>" is <number> ms; it must be between 1 ms and 1 h
cannot bind function "<function>" with this timeout: this Client binds it with this signature and another timeout or none
cannot bind function "<function>" with this stand-in: this Client binds it with this signature and another stand-in or none
a callback type name must not be null and must be shorter than MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES = <number> bytes
<field> is <number> ms; it must be between 1 ms and 1 h
<field> is <number> ms; it must be at most 1 h
<field> is <number>; it must be in 1..<number> after rounding up to a multiple of 64 (MPCABI_MAX_STACK_BYTES)
ServerOptions::maxLinksPerConnection is <number>; it must be in 1..65535
ServerOptions::maxResponderThreads is 0; it must be at least 1
ThreadOptions::stackBytes is <number>; Windows thread stacks are limited to <number> bytes
heap handle is NULL
heap query output pointer is NULL
mpcabi_heap_create: out_heap is NULL
mpcabi_heap_open: out_heap is NULL
mpcabi_heap_alloc: out_pointer is NULL
mpcabi_heap_alloc_zeroed: out_pointer is NULL
mpcabi_heap_options_init: options is NULL
mpcabi_heap_options_init: options_size <number> is not in <minimum> to 4096
mpcabi_heap_options.struct_size <number> is not in <minimum> to 4096
mpcabi_heap_options: a byte past the options this library knows is not 0
mpcabi_heap_options.reserved is not 0
mpcabi_heap_options.windows_global_namespace is not 0 or 1
mpcabi_heap_options.posix_mode is above 07777
```

Change the value, or configure mpcabi with a larger limit ([limits](reference/limits.md)). A C options struct comes
from `mpcabi_heap_options_init(&options, sizeof options)`. The `get()` calls of one function and signature on a
`Client` give the same timeout and stand-in ([options](guides/wrap-a-c-api.md#give-get-a-stand-in-or-a-timeout)).

<a id="signature-mismatch"></a>

## `the peer refused the <call> for a signature mismatch: <peer text>`

`RpcError` (`ProtocolMismatch`): the type that the client gave `get()` differs in shape from the bound function's,
and the server refused the call before reading an argument. `<peer text>` gives both fingerprints:

<!-- message -->
```text
function <function> has the signature fingerprint <hex>, the caller <hex>
```

Declare each signature once, in a header that both sides include
([sharp bit 6](sharp-bits.md#6-only-the-shape-of-a-signature-is-checked)). A registration fails in the same way, with
`CallbackError` (`ProtocolMismatch`), when the client's callback type differs from the server's:
`callback type "<name>" has the signature fingerprint <hex> on the server, <hex> here`.

<a id="not-bound"></a>

## `no function of this name is bound`

`RpcError` (`InvalidName`), after `the peer refused the call of <function>: `: the server binds no function of that
name. The two sides spell it differently, the server bound it after it started
([getting started](getting-started.md#call-a-function-in-another-process)), or another program serves the endpoint.

<a id="remote-error"></a>

## `the <call> failed on the peer: <peer text>`

`RemoteError` (`Remote`): the server function, or the client's callback handler, threw. `<peer text>` is its
`what()`, cut at 255 bytes, or `the handler threw an exception that is not a std::exception`. Return statuses across
processes instead ([sharp bit 5](sharp-bits.md#5-exception-types-do-not-cross-processes)). A call also fails this way
when the server cannot read its arguments:

<!-- message -->
```text
no callback of type "<name>" and object id <number> is registered on this connection
the server binds no stubs for the type of this callback parameter
a callback of type id <hex> arrived for a parameter of callback type "<name>"
```

The first names a callback pointer whose registration ended or belongs to another connection; the others come from
peers that declare their callback types differently ([callbacks](guides/callbacks.md)).

<a id="closed"></a>

## `the connection closed during the <call>; its outcome is unknown`

`TransportError` (`Closed`): the connection closed while the call waited, because a thread closed the `Client` or the
server process died. The server function may have run
([handle errors](guides/handle-errors.md#handle-the-unknown-outcome-of-a-failed-call)). These come from a
connection that closed, or a `Client` that is empty, before the call or the registration ran:

<!-- message -->
```text
the connection closed before the <call> was sent
connection <number> is closed
connection <number> is closed; no link can start
connection <number> closed while this thread created its <link kind>
the server closed call link <number> of connection <number> before this thread attached it
the peer closed the connection
the Client of this function pointer is closed
cannot bind function "<function>": the Client is closed
cannot register callback type "<name>": the Client is closed
the Client closed while callback type "<name>" was registered
the connection of this manual call is closed
the Client is empty: default-constructed or moved from
cannot bind function "<function>": the Client is empty, default-constructed or moved from
cannot register callback type "<name>": the Client is empty, default-constructed or moved from
cannot unregister a callback: the Client is empty, default-constructed or moved from
the Client of this manual call is empty or gone
connection <number> is closed; it takes no release
the connection was created before fork; it is not usable in this process
the server of endpoint <endpoint> was started before fork; it is not usable in this process
```

Connect again, and get new function pointers from the new `Client`
([sharp bit 8](sharp-bits.md#8-kept-pointers-can-reach-another-connection)).

<a id="call-timeout"></a>

## `the call of <function> got no reply within its timeout of <number> ms`

`TransportError` (`Timeout`), or the last error of a `noexcept` pointer, with
`; its outcome is unknown and the Client is closed` added: the call waited longer than the timeout that `get()` gave
its pointer, and closed the `Client`. The server function runs on and may finish
([handle errors](guides/handle-errors.md#handle-the-unknown-outcome-of-a-failed-call)); the other calls of the
`Client` fail as after `close()`. Connect again. If the server is slow rather than hung, give the pointer a longer
timeout ([threading](concepts/threading.md#timeouts)).

<a id="limit"></a>

## A limit is exhausted

`RpcError`, `CallbackError`, `StackError` or `HeapError` (`Exhausted`). The message names the limit:

<!-- message -->
```text
link limit reached: maxLinksPerConnection = <number> (ServerOptions::maxLinksPerConnection)
cannot bind function "<function>": all MPCABI_MAX_FUNCTION_COUNT = <number> function pointers of its signature are bound
cannot bind function "<function>": MPCABI_MAX_FUNCTION_COUNT = <number> functions are bound
cannot register callback type "<name>": all <number> stubs of its CallbackStubSet<T, N> on the server are bound; N is at most MPCABI_MAX_CALLBACK_SLOT_COUNT = <number>
cannot register callback type "<name>": this Client has MPCABI_MAX_CALLBACK_OBJECT_COUNT = <number> registrations
cannot register callback type "<name>": this Client has MPCABI_MAX_CALLBACK_TYPE_COUNT = <number> types
cannot declare callback type "<name>": MPCABI_MAX_CALLBACK_TYPE_COUNT = <number> types are declared
cannot bind <number> more callback types: MPCABI_MAX_CALLBACK_TYPE_COUNT = <number> are bound in this process
a request at depth <number> exceeds MPCABI_MAX_FRAME_DEPTH = <number>
a call registers at most 16 copy-backs
MPCABI_MAX_FAULT_MAPPED_HEAPS (<number>) shared heaps are already open in this process
the server of endpoint <endpoint> has no connection ids left
the server used every link serial of its instance
stack overflow
```

Give a `ServerOptions` field another value when the server starts; configure mpcabi with another `MPCABI_MAX_*` limit
for every module and peer ([limits](reference/limits.md)); close the `Client`s that you no longer use, which frees
their function pointers. No option changes the 16 copy-backs of a call
([fixed limits](reference/limits.md#fixed-limits)). `stack overflow` means that the arguments, the pushed data or the
result exceed the stack: raise `ServerOptions::stackBytes`, or pass large data through the heap
([pass buffers](guides/pass-buffers.md#raise-the-stack-size)). A thread's first call beyond
`ServerOptions::maxResponderThreads` server threads fails with a message that ends with
`its responder thread limit is reached (ServerOptions::maxResponderThreads)`. The connection ids and the link serials
of one server run out after 2^32 - 1 of each: start the server again.

<a id="thread-exiting"></a>

## `thread is exiting`

`RpcError` (`RuntimeError`): a `thread_local` destructor made a call after mpcabi released the thread's state. The
state goes after the `thread_local` objects that the thread constructed after its first use of mpcabi, and before the
earlier ones; with mpcabi as a Windows DLL, before every `thread_local` of the executable. Make the call before the
thread ends ([threading](concepts/threading.md#close-and-stop)).

<a id="watcher-call"></a>

## `watcher threads cannot make calls`

`RpcError` (`RuntimeError`): a call from `onConnect`, `onDisconnect` or `onCallbackReleased`, or from a
`ThreadOptions` hook of an accept or watcher thread. These threads relay the events of connections, so a call there
would wait for itself. Make the call from a thread of your own.

<a id="run-on-server-thread"></a>

## `run() called on a thread of this server`

`RpcError` (`RuntimeError`): a server function or a connection hook called `run()`, which would wait for itself.
Call `requestStop()` there ([shutdown](guides/shutdown.md#stop-from-a-server-function)).

<a id="hang"></a>

## A call never returns

Check where the threads wait: in a debugger, mpcabi's threads are named `mpcabi-acc` (accept), `mpcabi-n` (one per
connection), `mpcabi-s` (one per calling client thread), `mpcabi-m` (one per `Client`) and `mpcabi-cb` (callbacks),
and `stats()` of the `Client` and the `Server` counts links and threads. Causes:

- The server function, or the server process, never returns: a call has no timeout unless its function pointer has one
  ([sharp bit 4](sharp-bits.md#4-a-call-waits-without-a-timeout)).
- A handler called the same server through a second `Client`
  ([sharp bit 9](sharp-bits.md#9-a-handler-that-calls-the-server-through-another-client-can-deadlock)).
- The thread that closes the `Client` holds a lock that a running handler takes
  ([sharp bit 11](sharp-bits.md#11-close-clients-and-destroy-servers-outside-dllmain-dll-static-destructors-and-handler-locks)).
- On Windows, a `thread_local` destructor closes a `Client` or stops a `Server` while a library thread must start
  ([threading](concepts/threading.md#close-and-stop)).
- A server function that runs on a thread of yours, nested in a callback that this thread called, destroys its
  `Server` or calls `run()` ([shutdown](guides/shutdown.md)).

<a id="callback-registration"></a>

## A callback cannot be registered or read

`registerCallback()` throws `CallbackError` (`InvalidName`) with `the server binds no stubs for callback type "<name>"`
when the server has no `CallbackStubSet` of that wire name: add one to `ServerOptions::callbackStubs`
([callbacks](guides/callbacks.md#add-a-callbackstubset-on-the-server)). Other failures of callbacks:

<!-- message -->
```text
no terminated copy is attached for the string; the server's CallbackStubSet needs a CopyCString for its parameter
no copy of <number> bytes is attached for the pointer
the pointer lies outside the segments of the heap
the callback pointer is not registered with this Client
the callback pointer is not registered with this connection
the callback pointer to unregister is not registered with this Client
the local function to pair with the callback is null
the local function is paired with another registration of this Client
a server sends no callback but null
cannot register callback type "<name>": this Client names its C++ type "<declared name>"
callback type name "<name>" belongs to another C++ type on this Client
cannot declare callback type "<name>": the type is declared as "<declared name>" already
callback type name "<name>" belongs to another type already
```

A handler copies a string only when the server's stub set names its parameter in `CopyCString`, and `resolve()`
accepts only a pointer into the heap ([callbacks](guides/callbacks.md#copy-pointer-arguments)). A function pointer
argument must be a stub that this `Client` registered, or a local function paired with one; a server function returns
no callback but null. The `Server` constructor refuses stub sets that conflict and names both sides, as in:

<!-- message -->
```text
callback type "<name>" cannot be bound: an earlier Server bound its C++ type as "<other name>"
callback type "<name>" cannot be bound with <copy list>: a set of this Server binds it with <copy list>
callback type names "<name>" and "<other name>" have one type id
```

Give each callback type one wire name and one `CopyCString` list, declared by one module
([callbacks](guides/callbacks.md#declare-the-type-in-the-shared-header)); rename one of two names that hash to one id.
A stub that the server calls after its registration ended returns the policy value, with `Closed` and one of these as
its last error ([sharp bit 8](sharp-bits.md#8-kept-pointers-can-reach-another-connection)):

<!-- message -->
```text
the registration of the callback is not in effect
the Client of the callback is gone
the callback of type "<name>" is released: the connection of its registration closed
```

<a id="pushed-data"></a>

## `the string of <number> bytes at offset <number> does not end with its terminator`

`StackError` (`InvalidArgument`) from `currentCString()`: the data that the caller pushed does not end with `'\0'`;
push a string with `pushCString()` ([pass buffers](guides/pass-buffers.md#pass-a-c-string)). Other failures of the
data that a call carries:

<!-- message -->
```text
pushCString() got a null string
stack array source is null
the copy-back destination is null
currentCString() got an address of 0 bytes
currentStackPointer() runs outside a server function
stack access out of range
stack access outside used extents
stack pointer is misaligned
stack size multiplication overflow
```

The last four mean that a `RemoteStackAddress` does not lie in the data of the call that the server function runs.

<a id="heap-size"></a>

## `shared heap sizes must be multiples of the host page size`

`HeapError` (`InvalidArgument`) from `ServerHeap`, or `mpcabi_status_invalid_argument` from `mpcabi_heap_create`:
`reservedBytes` and `segmentBytes` must be multiples of the page size, 4 KiB on x86-64. Other checks of the sizes and
the base, all made before anything is reserved:

<!-- message -->
```text
shared heap segment size is too small
shared heap segment count is outside supported bounds
shared heap reserved size is smaller than one segment
shared heap reserved size exceeds configured segment capacity
shared heap segment size exceeds allocator metadata range
shared heap base address must be a multiple of <number> bytes
shared heap window at <address> of <number> bytes passes the end of the address space
```

A segment takes at least 4096 bytes and less than 4 GiB, `reservedBytes` holds one segment and at most `maxSegments`
of them, up to `MPCABI_MAX_HEAP_SEGMENT_COUNT`, and a fixed base is a multiple of 64 KiB on Windows and of the page
size on Linux ([shared heap](guides/shared-heap.md#create-the-heap-in-the-owner)).

<a id="heap-name-in-use"></a>

## `shared memory object already exists`

`HeapError` (`OsError`) from `ServerHeap` or `mpcabi_heap_create`, after `shared heap control object <path>: ` or
`shared heap segment <path>: `: another owner has the heap, a process still has it open (Windows), or an owner that
crashed left its names (Linux). On Linux, remove `/dev/shm/<name>.heap.*` once no process uses the heap; on Windows
the names go with the last process that has the heap open. A server that crashed leaves `/dev/shm/<endpoint>.l`,
which the next server takes over, and the objects of connections that had not attached, which you remove once no
server runs on the endpoint.

<a id="dev-shm-full"></a>

## `shared memory creation failed: no space left for the object (is /dev/shm full?)`

Linux: `/dev/shm` has no room for a new object. A connection, each link and each heap segment take their full size
when they are created. A container gets 64 MB by default: give it more with `docker run --shm-size`. Remove what
crashed processes left ([above](#heap-name-in-use)), or use fewer calling threads per connection or a smaller
`ServerOptions::stackBytes` ([limits](reference/limits.md#memory-per-link)). Through `connect()`, the client sees
`the server of endpoint <endpoint> could not create the control block of the connection`.

<a id="fault-backend"></a>

## `fault mapping backend <backend> unavailable: <os message>`

`HeapError` (`OsError`) from creating or opening a heap: the fault backend, which maps heap segments on first touch,
cannot run in this process. `<backend>` is `userfaultfd`, the Linux default, `SIGSEGV handler` or
`vectored exception handler`. userfaultfd fails when:

- the kernel refuses unprivileged use: `vm.unprivileged_userfaultfd` is 0, the process lacks `CAP_SYS_PTRACE`, and
  Linux is older than 5.11;
- a seccomp filter refuses the `userfaultfd` system call, as the default profile of Docker does;
- the reason starts with `mlockall(MCL_FUTURE) is in effect`: the process locks its future mappings, so no page fault
  would reach the backend.

Or build mpcabi with `-DMPCABI_LINUX_FAULT_BACKEND=signal` ([fault mapping](concepts/fault-mapping.md#the-backends-and-choosing-one)).
When userfaultfd cannot register a heap's window, for example under strict overcommit, the message is
`fault mapping backend <backend> cannot serve the shared heap window: <os message>`. Tests that need the backend exit
with code 77, which CTest reports as skipped; `MPCABI_REQUIRE_FAULT_BACKEND=1` makes that a failure.

<a id="heap-open-failed"></a>

## `shared heap control object <path>: <os message>`

`HeapError` from opening or creating a heap, naming its control object: `/dev/shm/<name>.heap.control` on Linux,
`Local\<name>.heap.control` or `Global\<name>.heap.control` on Windows. When a heap is opened, both of these give
`OsError`:

- the object does not exist (`errno 2`, `error 2`): the owner has not created the heap yet or closed it, or
  systemd-logind removed it on Linux ([damage](how-to-corrupt.md#removing-names-that-are-in-use)); open the
  heap once the owner runs ([shared heap](guides/shared-heap.md#open-it-in-the-peer));
- access is denied (`errno 13`, `error 5`): let the opener's account open the heap's objects
  ([permissions](guides/permissions.md#do-the-same-for-heaps)).

A segment that cannot be mapped gives `could not map shared heap segment <index>: <os message>`, and on Windows the
heap's lock `shared heap lock of <path>: <os message>`.

<a id="heap-window-in-use"></a>

## `shared heap window at <address>: <os message>`

`HeapError` (`OsError`) from opening a heap, or from creating one at a fixed base: another mapping of this process
lies in the heap's address range, often an object of a connection made before the heap was opened. Open the heap
before you connect ([shared heap](guides/shared-heap.md#open-it-in-the-peer)), or give the owner a fixed base.
Without a fixed base, `shared heap window: <os message>` means that the address space has no room for `reservedBytes`.

<a id="heap-not-ready"></a>

## `shared heap <name> is still being created`

`HeapError` (`Timeout`) from opening a heap whose owner has not finished creating it: at once on a Linux system without
atomic publication, and on Windows after `HeapOptions::openTimeout`, 5 s by default, with
`after HeapOptions::openTimeout or mpcabi_heap_options.open_timeout_ms` added. Open it again. A creation that did not
finish also gives:

<!-- message -->
```text
shared heap <name>: its owner failed to create it
shared heap <name>: its owner died while creating it
```

The first is `RuntimeError`, the second `Abandoned` (Windows). Create the heap again
([shared heap](guides/shared-heap.md#recreate-the-heap-after-its-owner-died)).

<a id="heap-layout"></a>

## `<field>: heap <number>, this process <number>`

`HeapError` (`ProtocolMismatch`) from opening a heap that another build created. `<field>` is
`shared heap layout version`, `pointer size`, `MPCABI_MAX_HEAP_SEGMENT_COUNT`, `MPCABI_MAX_OBJECT_NAME_BYTES`,
`heap payload alignment` or `shared heap control block size`. Build the owner and the openers from one release with
the same limits ([damage](how-to-corrupt.md#mixing-builds)). Other refusals of an open:

<!-- message -->
```text
shared heap control object is not an mpcabi heap: magic <hex>
shared heap control object is smaller than its control block: object <number> bytes, control block <number> bytes
fixed base address: heap <hex>, requested <hex>
```

The first names an object of another kind under the heap's name, and the second one shorter than its header says. The
third means that the opener's `HeapOptions::fixedBaseAddress` is neither null nor the owner's base. A message that
starts with `shared heap geometry does not match the reserved window` means that the heap was created again under its
name while this process opened it: open it again.

<a id="heap-malloc-null"></a>

## Heap `malloc` returns null

The last error says why, after `shared heap <name>: ` ([sharp bit 13](sharp-bits.md#13-one-allocation-fits-in-one-segment-and-only-the-owner-grows-the-heap)):

<!-- message -->
```text
an allocation takes 1 to maxAllocationBytes() bytes, which a larger segmentBytes raises
calloc count times size overflows
no segment has room, and reservedBytes and maxSegments allow no more segments
no segment has room, and only the owner adds segments
out of memory while adding a segment
```

The first two are `InvalidArgument`: allocate less, or create the heap with larger segments. The others are
`Exhausted`: free blocks, or create the heap with a larger `reservedBytes` and `maxSegments`; in another process than
the owner, let the owner allocate. A segment that cannot be added or mapped gives
`shared heap segment <path>: <os message>` or `could not map shared heap segment <index>: <os message>`, and an empty
handle `shared heap handle is empty`. `free` sets `InvalidArgument` for a pointer that it ignores
([damage](how-to-corrupt.md#freeing-a-block-twice-or-with-the-wrong-allocator)):

<!-- message -->
```text
shared heap free: the pointer is not in a committed segment of this heap
shared heap free: the pointer is not the payload of a block
shared heap free: the block is free already
```

<a id="heap-retired"></a>

## `shared heap retired`

`Abandoned`, the last error of every heap call in every process: a process died inside a heap operation and left the
allocator inconsistent, or the allocator's records failed a check, which the call that found them reported as
`ProtocolMismatch` with `shared heap metadata failed validation: ...`. The heap stays retired: create a new one
([damage](how-to-corrupt.md#killing-a-process-inside-a-heap-operation)).

<a id="windows-access"></a>

## Access is denied across sessions or accounts

Windows: `connect()` times out, or a server or a heap cannot create its objects, with 2 or 5 as `<number>`:

<!-- message -->
```text
<operation> failed with error <number>
CreateFileMappingA failed with error 5: creating a Global\ section needs SeCreateGlobalPrivilege
```

A `Local\` object is visible only in the session of its creator, console or Remote Desktop, and its security
descriptor decides which accounts open it. For peers in other sessions, give both sides `ObjectNamespace::Global`;
creating a `Global\` section needs `SeCreateGlobalPrivilege` ([permissions](guides/permissions.md#choose-the-namespace)).
For peers of other accounts, grant them `GR|GW|GX` in an SDDL
([permissions](guides/permissions.md#grant-rights-with-an-sddl)). An SDDL that Windows cannot parse fails with
`ConvertStringSecurityDescriptorToSecurityDescriptorA failed with error <number>`.

<a id="peer-damage"></a>

## A message names a field of a shared object

Messages such as these mean that a process wrote into mpcabi's objects, or that the peers come from different builds:

<!-- message -->
```text
link <link name>: <problem>
control block <control block name> has object kind <number>, not a control block
the peer refused a <link kind> request as invalid
the server of endpoint <endpoint> found the connect request invalid
shared heap metadata failed validation: segment <index>, offset <offset>: <check>
invalid shared heap geometry: <field> <number>
```

mpcabi checked a copy and refused it ([trust model](../SECURITY.md#trust-model)). Find the process that writes there
([damage](how-to-corrupt.md#writing-into-heap-or-connection-memory)), and build every peer from one release
([damage](how-to-corrupt.md#mixing-builds)).

<a id="resources"></a>

## Threads, memory or handles run out

The system refused something that a connection, a link or a heap needs:

<!-- message -->
```text
out of memory
out of memory starting library thread <thread name>
cannot start library thread <thread name>
the server of endpoint <endpoint> could not start the thread of the connection
the server of endpoint <endpoint> could not create the control block of the connection
the server of endpoint <endpoint> refused the connection
the server could not create a <link kind>
the peer could not start the responder thread of a <link kind>
cannot create link <link name>: <os message>
cannot open link <link name>: <os message>
cannot open control block <control block name>: <os message>
cannot open the wait words of <object>: <os message>
cannot open the listener slot word of endpoint <endpoint>: <os message>
ringing the listener of endpoint <endpoint> failed
waiting on the listener of endpoint <endpoint> failed
waiting on the listener of endpoint <endpoint> failed; the server stopped
waking the receiver on link <link name> failed; the link is closed and the message may be lost
waiting on link <link name> failed; the link is closed
waiting for room in the release ring of connection <number> failed
cannot register the fork handlers: pthread_atfork failed with error <number>
shared heap: out of memory
out of memory for the shared heap registry
out of memory for a heap handle
```

Free memory and handles, raise the limits of the process on threads and files (`ulimit -u`, `ulimit -n`), or use fewer
calling threads per connection and a smaller `ServerOptions::stackBytes`, which sets the shared memory of each link
([limits](reference/limits.md#memory-per-link)).

<a id="configure"></a>

## Configure or the compiler fails

- Configure stops with `mpcabi supports x86-64 only, not X86`: the shell loaded the 32-bit tools of Visual Studio.
  Load the 64-bit tools ([getting started](getting-started.md#set-up)), then configure again with `--fresh`,
  which drops the cached compiler.
- `CMake 3.25 or higher is required`: install a newer CMake, for example with `uv tool install cmake`.
- A warning fails the build, marked `-Werror` by GCC and Clang or `C2220` by MSVC: at top level, mpcabi turns its
  warnings into errors, and a compiler newer than those that CI tests can warn of more
  ([platforms](reference/platforms.md#operating-systems-architectures-and-compilers)). Configure with
  `-DMPCABI_WARNINGS_AS_ERRORS=OFF`.
- `find_package(mpcabi)` fails with `Could not find a package configuration file provided by "mpcabi"`: add the prefix
  that mpcabi was installed into to `CMAKE_PREFIX_PATH` ([CMake](guides/cmake-integration.md#use-find_package)).

<a id="build"></a>

## `MPCABI_<MACRO> differs from the value mpcabi was built with (MPCABI_CONFIGURED_<MACRO>)`

An `#error` of `<mpcabi/config.hpp>`, whose message goes on with `; reconfigure mpcabi instead of defining it`: a file
defines a limit macro, such as `MPCABI_MAX_FUNCTION_COUNT`, with another value than the configured mpcabi. Set limits
when you configure mpcabi ([limits](reference/limits.md)). The MSVC linker reports `LNK2038` for object files built
against mpcabi with different limits (`mpcabi_config`), and for a consumer built with another runtime library or
configuration than mpcabi (`RuntimeLibrary`, `_ITERATOR_DEBUG_LEVEL`)
([CMake](guides/cmake-integration.md#match-the-msvc-runtime-and-debug-postfix)). A link line written by hand needs
`-pthread`, and `-lrt` with glibc before 2.34 ([CMake](guides/cmake-integration.md#use-pkg-config)).

<a id="static-assert"></a>

## A `static_assert` of mpcabi fails

The compiler stops at a rule of the API, which the message states:

<!-- message -->
```text
get<T>() takes a function pointer type
getManual<T>() takes a function pointer type
registerCallback<T>() takes a function pointer type
unregisterCallback() takes a callback pointer
bind() takes a function pointer
a callback is a function pointer
a callback type is a function pointer type
a callback handler is called as handler(CallbackCall&, parameters of T...)
CallbackPolicy::onFailure must be noexcept
a stand-in takes over the failed calls of a noexcept function pointer: declare T noexcept
FailureValue<E> needs an enum, a class or a pointer to one; give an int or long status a stand-in instead
FailureValue::onFailure must be noexcept
CallbackStubSet<T, N> needs 1 <= N <= MPCABI_MAX_CALLBACK_SLOT_COUNT
more CopyCString than MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT
CopyCString<I> needs parameter I of type char* or const char*
TransferKind::Value copies bytes; specialize IpcTypeTraits for a type that is not trivially copyable
unknown TransferKind
a handle is a pointer
a copy-back copies bytes, so T must be trivially copyable
pushRange reads the range twice, so it needs a forward iterator
stack objects must be trivially copyable
stack arrays must be trivially copyable
stack object alignment exceeds MaxStackAlignment
stack array alignment exceeds MaxStackAlignment
stack pointer alignment exceeds MaxStackAlignment
C++17 stack deserialization without compiler bit-cast support requires a default-constructible wire type
MaxStackBytes must be at most 1 GiB
MPCABI_<option> must be in <minimum>..<maximum>
MPCABI_POSIX_PRIORITY_INHERITANCE must be 0 or 1
```

A type that is not trivially copyable needs an `IpcTypeTraits` specialization
([pass buffers](guides/pass-buffers.md#write-a-trait-that-checks-what-it-reads)), and a value aligned to more than 64
bytes cannot travel in a call. The last three come from options configured out of their range. Other assertions and
`#error`s of mpcabi check its own layouts and the platform, and pass on every
[supported platform](reference/platforms.md).

<a id="system-call"></a>

## `<operation> failed: <os text> (errno <number>)`

A system call failed, Linux style; Windows writes `<operation> failed with error <number>`, and a process-local event
or mutex writes `<operation> failed` alone for a `pthread_*` call. `<operation>` names the call, such as
`shm_open open` or `OpenFileMappingA`, and longer messages carry this text after the object that they name. The number
decides: 2 means that the object does not exist (`ENOENT`, `ERROR_FILE_NOT_FOUND`), 13 or 5 that access is denied
(`EACCES`, `ERROR_ACCESS_DENIED`) and 28 that `/dev/shm` is full (`ENOSPC`). `os::Error::kind()` and `nativeCode()`
give both. The os and thread layers also report:

<!-- message -->
```text
invalid shared memory name
shared memory size must be non-zero
shared memory object is smaller than expected
Windows placeholder mappings are unavailable
cannot reserve a fixed null address
invalid object name
another process is creating the object
liveness needs a shared object opened with SharedMemoryOptions::keepDescriptor
liveness needs a mapped shared object
liveness token is held by another owner
liveness token cannot reopen the object: its name now refers to another object
shared mutex word is already initialized
shared mutex word is not initialized
pthread_mutex_init for a PTHREAD_MUTEX_ROBUST process-shared mutex failed
MPCABI_POSIX_PRIORITY_INHERITANCE=1: a priority-inheritance shared mutex cannot be shared across pid namespaces
wait word event <event name> already exists
<operation> <event name> failed with error <number> (no creator handle exists, or it uses another WakeMode)
<operation> <event name> failed with error <number> (the name belongs to another kind of object)
```

`Windows placeholder mappings are unavailable` before Windows 10 version 1803. The priority-inheritance message comes
from a heap or mutex of another pid namespace, which such a lock refuses.
