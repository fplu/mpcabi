# Security policy

## Supported versions

Security fixes go into the latest 0.1.x release. [Compatibility](docs/reference/compatibility.md) says what a release
may change.

| Version | Security fixes |
|---|---|
| 0.1.x | Yes |

## Reporting a vulnerability

Report it through [GitHub private vulnerability reporting](https://github.com/fplu/mpcabi/security/advisories/new), not
in a public issue. Include:

- the mpcabi version, static or shared, and each limit set to a value other than its default;
- the Windows version and build, or the Linux distribution, kernel version and `vm.unprivileged_userfaultfd`;
- the compiler and its version, and on Linux the fault backend (`MPCABI_LINUX_FAULT_BACKEND`);
- a reproducer, what it does and what you expected.

The maintainer acknowledges a report within 14 days. Keep it private until a fix is released or a publication date is
agreed.

## Trust model

mpcabi is a transport: it moves arguments, results, buffers and pointer values between processes as the caller passed
them, and checks none of them.

- It checks only its own metadata in shared memory: the headers of its shared objects and messages, and the records of
  the heap allocator. It checks a copy, each field read once, so a peer that changes the metadata meanwhile cannot lead
  it out of bounds. Metadata that fails a check fails the connect, breaks the link or the connection with
  `TransportError` (`ProtocolMismatch`), or retires the heap.
- Every pointer, `const char*` included, travels as an address, which points to the same data in the receiver only
  inside a shared heap that both processes map. mpcabi copies the data behind a pointer only through a helper that you
  call, such as `ManualCall::pushCString()` or `CopyCString`.
- Any process that can open the endpoint's shared objects can connect, call every bound function and register
  callbacks. There is no authentication and no authorization per function; a connection id is a counter, not an
  identity.
- Any process that can open a heap can read and write all of it, the allocator's records included.

## What mpcabi checks

| Shared object | What the reader checks before use | When a check fails |
|---|---|---|
| Listener | Protocol version and data model; object kind, sizes, slot count, offsets and nonce | Connect fails with `TransportError` (`ProtocolMismatch`) for another version or data model, and otherwise retries until its handshake timeout <!-- test: TransportListener.ClientValidatesEveryHeaderField --> |
| Connect request | The state of its listener slot and the client's stack bound | The server refuses the request; a slot in an unknown state stays busy until its client's process ends <!-- test: TransportValidation.MalformedListenerSlotIsLeftAloneOrReclaimed --> |
| Control block | Kind, protocol version, data model, connection id, nonce, the limits that both peers must share, stack size, link limit, release capacity, layout and size | Connect fails with `TransportError` (`ProtocolMismatch`) <!-- test: TransportControlBlock.LayoutMismatchFailsTheOpen --> <!-- test: TransportControlBlock.WireValueMismatchNamesTheOption --> |
| Link request | Its kind and serial, and the state of its slot | The request is refused, or its thread gets `TransportError` (`ProtocolMismatch`) <!-- test: TransportValidation.MalformedRequestSlotIsRejected --> |
| Link | Kind, protocol version, data model, ids, sizes, offsets and state | The link is not used: `TransportError` (`ProtocolMismatch`) <!-- test: TransportValidation.LinkHeaderMismatchFailsTheOpen --> |
| Message | Mailbox state bits; kind, depth, flags and failure code; data extents inside the stack; pointer copies inside the data. Names and texts are cut at the end of their fields | The link closes and its call fails with `TransportError` (`ProtocolMismatch`); `ServerStats::brokenLinks` counts it, and the connection serves on <!-- test: TransportValidation.UnknownMailboxBitsBreakTheLink --> <!-- test: TransportValidation.InvalidExtentsBreakTheLink --> <!-- test: TransportValidation.HeaderFlippingRaceStaysInBounds --> |
| Release ring | Its head and tail against its capacity | The connection closes <!-- test: TransportValidation.ReleaseTailBeyondCapacityClosesTheConnection --> |
| Call | A bound function name and its signature fingerprint, before any argument is read; each callback argument against the callbacks registered on the connection | The call is refused (`InvalidName`, `ProtocolMismatch`) or fails on the peer (`Remote`) <!-- test: RpcErrors.SignatureMismatchFailsWithProtocolMismatch --> <!-- test: RpcMetadata.CallbackDescriptorOfAnUnknownTypeOrAnotherConnectionFails --> |
| Data of a call | Each read lies inside the data received and is aligned; `currentCString()` and `copyCString()` check the terminator | `StackError` or `CallbackError` (`InvalidArgument`) <!-- test: Stack.RejectsOutOfRangeRead --> <!-- test: RpcMetadata.PointerCopyOutsideTheDataOrWithoutTerminatorIsRefused --> |
| Heap control block | Magic, layout version, pointer size, the limits it was built with, payload alignment, size and geometry | The open fails with `HeapError` (`ProtocolMismatch`) <!-- test: SharedHeapLayout.OpenNamesTheMismatchedLimit --> |
| Heap segments and blocks | Segment records and headers; block headers, links and free lists | `malloc`, `calloc` and `free` retire the heap: that call reports `ProtocolMismatch`, each later call in any process `Abandoned`. Open and `refresh()` fail with `ProtocolMismatch` <!-- test: SharedHeapValidation.FreeListCycleRetiresTheHeap --> <!-- test: SharedHeapValidation.SegmentHeaderMismatchRetiresTheHeap --> |

The C API checks its own arguments: null handles and outputs, names, sizes and option sizes
<!-- test: CAbiValidation.NullHandlesAndOutputPointersAreInvalidArguments -->.

## What your application must do

- Check every value that a peer sends as input from another program: handles, sizes, indexes, strings and pointers.
  Keep handles in a table and hand out ids ([wrap a library](docs/guides/wrap-a-c-api.md#pass-handles-as-ids)).
- Copy data out of a heap before you check it: a peer can change it between your check and your use. The data of a
  call is copied out of shared memory before the server function runs.
- Bound each read and copy by the size that you received or allocated.
- Decide who can open the objects: the namespace and an SDDL on Windows, the mode on Linux
  ([permissions](docs/guides/permissions.md)).
- Expect any process that can open the objects to break or stall your connections and heaps.

## Known limits

- mpcabi detects only a peer's death: a peer that lives but never answers keeps the caller waiting, unless the function
  pointer has a timeout, whose expiry closes the connection
  ([sharp bit 4](docs/sharp-bits.md#4-a-call-waits-without-a-timeout)).
- A client can use up what a server shares among its clients: the 64 connect slots of its listener, its
  `ServerOptions::maxResponderThreads` server threads and the stubs of each callback type.
- On Linux, a process that can open an object can shrink it, which raises SIGBUS in the processes that use it
  ([damage](docs/how-to-corrupt.md#shrinking-a-shared-memory-object)).
- Damage to the data in heap blocks goes unnoticed; damage to the allocator's records retires the heap
  ([damage](docs/how-to-corrupt.md#writing-into-heap-or-connection-memory)).
- Connections map their objects where the system chooses, so a heap opened after connecting can find its address range
  taken ([damage](docs/how-to-corrupt.md#mapping-other-memory-into-a-heap-window)).
- A server that keeps a callback pointer after its registration ended calls whichever client registers next, so one
  client's data can reach another client's handler
  ([sharp bit 9](docs/sharp-bits.md#9-kept-pointers-can-reach-another-connection)).

[What damages a shared heap or a connection](docs/how-to-corrupt.md) lists what processes and the system can do
outside the API.

## Scope

A vulnerability is a way for a process that can open mpcabi's objects to make mpcabi in another process read or write
out of bounds, use freed memory or crash through mpcabi's metadata, in a program that follows the documentation.

These are not vulnerabilities:

- the effects of the payloads and pointers that mpcabi forwards unchecked;
- denial of service by a process that can open the objects;
- changes to heap blocks by a process that opened the heap;
- the known limits above.
