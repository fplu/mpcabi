# Shared-heap allocator algorithm boundary

This directory is the root of the shared-heap allocation algorithm.

## Disclaimer

The current TLSF-style allocator implementation is a compact, reviewable implementation scaffold for the `mpcabi` shared-heap contract. It is not claimed to be a proven upstream TLSF implementation, a certified allocator, or a drop-in replacement for a formally reviewed allocator.

A project may replace the allocator algorithm with its own implementation, including a vendored and reviewed TLSF implementation, as long as the replacement preserves the input/output contract documented below.

## Allocator role

The allocator owns only the layout inside one already-mapped shared-memory heap segment. It does not create shared memory, map virtual addresses, install fault handlers, open peer heaps, or synchronize by itself. Those responsibilities belong to the surrounding layers:

```text
mpcabi::os::SharedMemory             creates/maps shared objects
mpcabi::os::VirtualAddressWindow     reserves or probes fixed virtual address windows
mpcabi::thread::SharedPriorityMutexRef serializes allocator mutation across processes
mpcabi::heap::SharedHeap             maps control/segments and calls the allocator
allocator algorithm                  manages blocks inside one segment
```

## Stable input/output contract

The allocator is called only while the owning `SharedHeap` holds the process-shared heap mutex.

### Segment initialization

Input:

```text
segmentBase      writable pointer to the mapped segment bytes in this process
segmentBytes     total mapped segment byte size
segmentIndex     logical segment index inside the heap
```

Preconditions:

```text
segmentBase != nullptr
segmentBytes >= minimum segment size
segmentBytes is fixed for the lifetime of the segment
caller holds the heap mutex
```

Output:

```text
segment header is initialized
one free block covers the usable payload range
free-list metadata is initialized
all stored addresses are segment-relative offsets, never process-local pointers
```

Failure model:

```text
no runtime failure after input validation by SharedHeap
invalid input is a programming error handled by the caller before entry
```

### Allocation

Input:

```text
segmentBase       writable pointer to one mapped segment in this process
requestBytes      requested payload byte count, already normalized by SharedHeap
alignment         required alignment, currently mpcabi::heap::DefaultAlignment
```

Preconditions:

```text
segmentBase points to a segment initialized by this allocator contract
requestBytes > 0
alignment is a power of two
alignment <= DefaultAlignment unless the public API is extended
caller holds the heap mutex
```

Output on success:

```text
returns a process-local pointer to usable payload bytes
returned pointer belongs to segmentBase
returned pointer is aligned to alignment
returned block stores enough payload for requestBytes
allocator metadata remains segment-relative and relocatable
```

Output on exhaustion:

```text
returns nullptr
segment state remains valid
caller may try another mapped segment or grow the logical heap
```

Failure model:

```text
no exceptions
no OS calls
no dynamic allocation
no blocking
```

### Free

Input:

```text
segmentBase       writable pointer to one mapped segment in this process
payloadPointer    pointer previously returned by allocation from this segment
```

Preconditions:

```text
payloadPointer == nullptr is accepted as a no-op at the SharedHeap layer
non-null payloadPointer must belong to the segment
caller holds the heap mutex
```

Output:

```text
block is marked free
adjacent free blocks are coalesced
free-list metadata is updated
segment remains usable for future allocation
```

Failure model:

```text
no exceptions
no OS calls
no dynamic allocation
no blocking
invalid pointer input is undefined behavior for the allocator algorithm and must be rejected by SharedHeap where possible
```

## Replaceability requirements

A replacement allocator must preserve these properties:

```text
1. Store no process-local pointer in shared metadata.
2. Use only segment-relative offsets in shared metadata.
3. Require no dynamic memory from the host process heap.
4. Require no OS call from allocate/free.
5. Require no synchronization primitive internally.
6. Work when the same segment is mapped at different addresses in different processes.
7. Return nullptr on exhaustion instead of growing by itself.
8. Leave segment state valid after allocation exhaustion.
9. Support coalescing or another bounded-fragmentation strategy suitable for long-lived shared heaps.
```

The public heap API is intentionally narrower than the algorithm. The stable external boundary is:

```cpp
void* mpcabi::heap::SharedHeap::malloc(std::size_t bytes);
void* mpcabi::heap::SharedHeap::calloc(std::size_t count, std::size_t bytes);
void  mpcabi::heap::SharedHeap::free(void* pointer) noexcept;
```

The C ABI boundary is:

```c
void* mpcabi_heap_malloc(struct mpcabi_heap_handle* heap, size_t bytes);
void* mpcabi_heap_calloc(struct mpcabi_heap_handle* heap, size_t count, size_t bytes);
void  mpcabi_heap_free(struct mpcabi_heap_handle* heap, void* pointer);
```

## Current algorithm shape

The current implementation is TLSF-style rather than a verbatim upstream TLSF copy:

```text
first-level size classes
second-level subdivisions
bitmaps for non-empty classes
per-class free lists
block splitting
neighbor coalescing
```

It is deliberately isolated behind the contract above so it can be replaced without changing the RPC, C ABI facade, OS mapping, or C++ allocator layers.

## Pointer-mode independence

The allocator algorithm is deliberately independent from interprocess mapping policy. It receives a local mapping address only as temporary execution input. It must write shared metadata as segment-local numeric positions, never as raw process-local pointers. Fixed-address mapping and invalid-pointer fault handling belong to the heap directory and OS mapping layers, not to this allocator algorithm.

## Container interaction

When the allocator needs more bytes than the currently mapped segment can provide, it returns `nullptr`. It does not commit pages, create shared-memory objects, or map address ranges. The owning `SharedHeap` container then decides whether another segment already exists, whether the logical heap may grow, and whether a fixed-address raw-pointer mapping must be committed before retrying allocation.

For raw-pointer mode, the container owns this sequence:

```text
allocator reports exhaustion
    -> container selects or creates the next segment id
    -> container publishes compact segment metadata in the heap control header
    -> container maps/commits the segment range in shared memory
    -> allocator initializes the segment header at the first page of the segment
    -> allocator retries allocation inside the mapped segment
```

The first allocator-controlled byte is the segment header at the first page of the committed segment. The heap control header, heap-window registry, shared-memory object naming scheme, page ownership, and fault resolution metadata are outside the allocator algorithm.
