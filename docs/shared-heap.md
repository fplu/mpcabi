# Shared heap

The shared heap is the copyless payload layer for C ABI-shaped calls.

## Public ownership model

Normal user code should use one of the RAII handles:

```cpp
mpcabi::heap::ServerHeap heap{"service.heap", 65536U, 16384U, 4U};
mpcabi::heap::ClientHeap heap{"service.heap"};
```

`ServerHeap` creates and owns the fixed-address heap window. Creation is strict: an existing name is an error. `ClientHeap` opens a server-owned heap at the same virtual address. A proxy server may own a `ClientHeap` to an upstream heap while serving its own clients.

The lower-level API is split by ownership. `SharedHeap::createNewAt` creates the owner heap. `SharedHeap::openExistingServerHeapAt` opens a proxy/client mapping. `SharedHeap::createOrOpenAt` remains for compatibility and low-level tests; production owners should use `createNewAt`.

## Pointer model

Public heap payloads are raw pointers. They are valid across processes only after initialization has mapped the same heap at the same addresses in every participant.

Initialization fails if the published heap window cannot be reserved, mapped, or attached to the fault backend. There is no heap-offset transport fallback.

## Growth and synchronization

A heap has one control shared-memory object and a bounded number of segment shared-memory objects. Construction fixes:

- logical reserved byte count;
- segment byte count;
- maximum segment count.

The heap grows by creating another segment while holding the process-shared heap mutex. Growth is bounded and never stores payload data in hidden process-local heap memory.

## Free contract

`free` is a low-overhead C ABI-style operation. The pointer must be null or an exact live payload pointer previously returned by this heap. Interior pointers, foreign pointers, and double frees are outside the supported contract.

The C ABI mirrors this rule: `mpcabi_heap_free` returns `void` and is not a validator. Use `mpcabi_heap_contains` only as a coarse ownership check before crossing an API boundary.

## Allocator

The segment allocator is TLSF-style:

- first-level size classes;
- second-level subdivisions;
- free-list heads stored in the segment header;
- bitmaps recording non-empty classes;
- boundary tags for splitting and coalescing.

Allocator metadata uses segment-local numeric positions. They are not part of the public C or C++ ABI.

## Fault hook and heap-window resolution

`FaultMappingGuard` installs the platform fault hook used by the fixed-address heap window layer.

- Windows: vectored exception handler for access violations.
- Linux/POSIX: `sigaction` hook for `SIGSEGV` and `SIGBUS` with `SA_SIGINFO`.

The handler is scoped to registered heap windows. It does not try to recover arbitrary invalid pointers.

Resolution is:

```text
fault address
    -> check process-local registered heap-window table
    -> reject if the address is outside every heap reserved window
    -> compute segment id from fixed base + segment size
    -> inspect the shared heap control header and segment record
    -> reject if the segment/page range is still reserved but not committed
    -> map/open the segment shared-memory object at the fault address range
    -> resume execution when the mapping succeeds
```

The tests cover positive and negative resolution across multiple registered heap windows and verify that one committed segment range may span several pages.


## Owner and proxy lifetime rule

`ServerHeap` owns the heap control object and segment objects. `ClientHeap` opens an existing heap and is a proxy/opener only. A proxy server that forwards raw pointers from an upstream heap does not own that heap; its lifetime guarantee is bounded by the upstream owner.
