# Shared-heap allocator

The allocator manages the blocks inside one mapped segment of a shared heap. It is a TLSF-style allocator: 16
first-level size classes, four second-level subdivisions each, bitmaps of the non-empty classes, one free list per
class, block splitting and coalescing of neighbors. The code lives in `src/heap/shared_heap.cpp`; under
`include/mpcabi/heap/detail/`, `shared_structs.hpp` holds the shared layout and `layout_access.hpp` turns segment
offsets into headers.

## Layers

<!-- diagram -->
```text
mpcabi::os::SharedMemory, os::VirtualAddressWindow   create, map and reserve the heap's objects and window
mpcabi::heap::detail::HeapRegistration               maps every segment of a heap in a process
mpcabi::thread::SharedMutexRef                       the heap lock, which serializes allocation and free
mpcabi::heap::SharedHeap                             maps segments, grows the heap and calls the allocator
allocator                                            manages the blocks of one segment
```

The allocator creates no shared memory, maps nothing, takes no lock and makes no system call. Allocation and free run
only while SharedHeap holds the heap lock, and only on a segment this process has mapped.

## Segment layout

<!-- diagram -->
```text
offset 0                         segment header (624 bytes): magic, index, size, pages, first block offset, bitmaps,
                                 free-list heads
offset FirstBlockOffset (624)    first block header (64 bytes), then its payload
...                              block header, payload, block header, payload, ... up to the segment end
```

- Blocks tile the segment from FirstBlockOffset to its end. Each block header holds the payload size, the offsets of
  the previous and next block, the free flag and, for a free block, the offsets of its neighbors in its free list.
- Shared metadata stores segment offsets, never process-local pointers, so a segment works at any address. Offset 0
  means none.
- FirstBlockOffset, the header size and every payload size are multiples of DefaultAlignment (16), so every payload is
  16-byte aligned on every platform. static_asserts in `shared_structs.hpp` tie these values together.

## Operations

| Operation | Input | Result |
|---|---|---|
| Initialize | a new segment, its size and index | the header and one free block covering the rest |
| Allocate | a size, rounded up to DefaultAlignment by SharedHeap | the first free block large enough, from the size class of the request up, split when the rest holds a header and more than 16 bytes; null when none fits |
| Free | a payload pointer | the block, merged with free neighbors, back in the free list of its size |

An allocation never spans segments. When no mapped segment has room, the allocator returns null and SharedHeap decides
whether the owner adds a segment.

## Metadata validation

Every process that maps a heap can write its segments, so the allocator validates its own metadata and never a
caller's payload. Each operation reads every shared field it uses once into a local, checks the local against the
geometry this process validated when it opened the heap, and uses only the local afterwards.

| What | Checks |
|---|---|
| Segment header | magic, index, size equal to the heap's segment size, first block offset equal to FirstBlockOffset |
| Every block offset read | at least FirstBlockOffset, room for a whole header before the segment end, a multiple of 16 |
| Every block read | block magic, payload inside the segment, next offset at the block's end (zero only for the last block), previous offset zero only for the first block and before the block otherwise |
| Free lists | a listed block is free and of the list's size class; before a list changes, the neighbors link back and a block without a previous one heads its list |
| Block chain | a neighbor that free merges or that a split moves links back to the block |

One step budget per operation, the segment size divided by the 64-byte header, bounds every walk. A segment holds
fewer blocks than that, so running out means the links form a loop.

When a check fails while malloc, calloc or free holds the heap lock, the heap is retired for every process: the lock is
poisoned, the call reports ProtocolMismatch naming the segment, offset and check, and every later call reports
Abandoned.

free reports a pointer with no block header before it, or the payload of a block that is free already, as
InvalidArgument and changes nothing; a merged block's absorbed header loses its magic, so a stale pointer into it is
noticed too. Any other pointer that is not a live allocation is undefined behavior.

`SharedHeap::checkInvariants()` and the recovery after a lock owner died run the same checks over the whole segment:
the block chain, the free lists against it, the bitmaps against the lists, no two adjacent free blocks, and aligned
block headers, payloads and sizes.

## Replacing the algorithm

A replacement must keep these properties:

1. Shared metadata holds segment offsets only, and stays inside the segment.
2. No allocation from the process heap, no system call and no lock of its own.
3. Every value read from shared memory is validated before it is used, with bounded walks.
4. Null on exhaustion, with the segment still valid; growth is SharedHeap's decision.
5. Payloads aligned to DefaultAlignment.
6. Coalescing or another way to bound fragmentation over a long-lived heap.
