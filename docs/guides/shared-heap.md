# How to pass large data through the shared heap

A shared heap is memory that every process which opens it maps at the same address, so a pointer into it means the same
in each ([why a fixed address](../concepts/payload-model.md#why-a-fixed-address)). A call passes such a pointer, and the
data stays in place: nothing is copied. The code comes from the tutorial of
[getting started](../getting-started.md#improve-performance-with-the-shared-heap), where the server owns the heap and
the client opens it. The [heap_proxy example](../../examples/heap_proxy) runs three processes, with the heap in a third one.

## Create the heap in the owner

The owner creates the heap with `ServerHeap` and is the only process that adds segments to it; in the tutorial, the
server. Create the heap before the `Server`, so that it exists for every client that connected
([examples/tutorial/server.cpp](../../examples/tutorial/server.cpp)):

<!-- snippet: examples/tutorial/server.cpp#heap -->
```cpp
// Before the Server, so that the heap exists for every client that connected. reservedBytes, 256 KiB, holds 4
// segments of segmentBytes, 64 KiB, which the server adds as its allocations need them.
mpcabi::heap::ServerHeap heap{endpoint, 256U << 10U, 64U << 10U};
gHeap = &heap; // for sum_in_heap
```

`ServerHeap` takes the heap's name, `reservedBytes` and `segmentBytes`. The heap reserves its window of `reservedBytes`
at once: the address range that it takes in every process. The owner maps segments of `segmentBytes` into the window
as its allocations need them. The optional `maxSegments`, `MaxHeapSegmentCount` by default, is the most segments that
`reservedBytes` may hold. Sizes that are not multiples of the page size make `ServerHeap` throw `HeapError`
(`InvalidArgument`) ([sizes](../troubleshooting.md#heap-size)), and an unavailable fault backend makes it throw
`HeapError` (`OsError`) ([fault mapping](../concepts/fault-mapping.md)). `ServerHeap` and `ClientHeap` throw `HeapError`,
which does not derive from `RpcError`: catch both, or `std::exception` as the tutorial does
([errors](../reference/errors.md)).

## Open it in the peer

A peer is any other process that opens the heap, with `ClientHeap`, which maps it at the owner's address. The owner
need not be an `rpc::Server`, nor a peer an `rpc::Client`. The tutorial client opens the heap before it connects, in
[examples/tutorial/client.cpp](../../examples/tutorial/client.cpp):

<!-- snippet: examples/tutorial/client.cpp#open-heap -->
```cpp
// The server names its heap after its endpoint. The heap opens first: connect() maps objects where the system
// chooses, and one of them could take the heap's address range.
mpcabi::heap::ClientHeap heap = openHeap(endpoint);
rpc::Client client = rpc::connect(endpoint);
```

`ClientHeap` throws `HeapError` (`OsError`) for a heap that does not exist yet:

<!-- snippet: examples/tutorial/client.cpp#wait-for-heap -->
```cpp
// Opens heap `name`, trying again for up to 10 s, as connect() waits for its server: the heap does not exist until
// the server has created it.
mpcabi::heap::ClientHeap openHeap(const char* const name)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (true)
    {
        try
        {
            return mpcabi::heap::ClientHeap{name};
        }
        catch (const mpcabi::heap::HeapError&)
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                throw;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
        }
    }
}
```

## Allocate a block

`malloc` returns a block in one segment, or null with the reason in the last error; it never throws
([errors](../reference/errors.md#error-contract)). A peer's `malloc` never adds a segment, so it fails with `Exhausted`
once the existing segments are full, while the owner's adds one. A client of heap_proxy fills a block:

<!-- snippet: examples/heap_proxy/peer.cpp#client-block -->
```cpp
// A text in the heap, which the proxy reads at the same address.
char* const sharedText = static_cast<char*>(heap.malloc(sizeof SharedText));
if (sharedText == nullptr)
{
    std::fprintf(stderr, "%s\n", mpcabi::lastErrorMessage());
    return EXIT_FAILURE;
}
std::memcpy(sharedText, SharedText, sizeof SharedText);
```

## Keep a container in the heap

`SharedHeapAllocator<T>` (`mpcabi/heap/allocator.hpp`) is a C++17 allocator that takes its storage from a heap, which
must outlive it. Its `allocate()` throws `std::bad_alloc` where `malloc` returns null. The tutorial client keeps its
numbers in a `std::vector`:

<!-- snippet: examples/tutorial/client.cpp#sum-in-heap -->
```cpp
// A vector whose numbers lie in the heap, at the same address in both processes; it frees them when it ends.
// heap() returns the SharedHeap that ClientHeap wraps, which the allocator takes.
const mpcabi::heap::SharedHeapAllocator<int> allocator{heap.heap()};
const std::vector<int, mpcabi::heap::SharedHeapAllocator<int>> heapNumbers({1, 2, 3, 4}, allocator);
// An ordinary function pointer: the call carries the address and the count, never the numbers.
const auto sumInHeap = client.get<long long (*)(const int*, std::size_t)>("sum_in_heap");
std::printf("sum of 1 2 3 4 in the heap = %lld\n", sumInHeap(heapNumbers.data(), heapNumbers.size()));
```

Only the elements lie in the heap: the vector object, with its pointers, stays in the memory of its process, so pass
`data()` and `size()`. An element that allocates memory of its own, such as a `std::string`, keeps it out of the heap.

## Pass the pointer

Pass the block's address as a pointer argument: it travels as an address and means the same in every process that maps
the heap. The receiver gets what the sender wrote, so check that the pointer lies in the heap and bound each read so
that it stays there ([trust model](../../SECURITY.md#trust-model)). The tutorial server checks both ends of the numbers:

<!-- snippet: examples/tutorial/server.cpp#sum-in-heap -->
```cpp
// Reads the numbers in place, in the heap where the client wrote them.
long long sum_in_heap(const int* const numbers, const std::size_t count)
{
    // The client chose both: check that the numbers fit in one block and lie in the heap. The sum checks no
    // value, so a client that changes them meanwhile changes only the result.
    // heap() returns the SharedHeap that ServerHeap wraps, which has contains().
    const mpcabi::heap::SharedHeap& heap = gHeap->heap();
    if ((count == 0U) || (count > heap.maxAllocationBytes() / sizeof(int)) || !heap.contains(numbers) ||
        !heap.contains(numbers + (count - 1U)))
    {
        throw std::invalid_argument{"the numbers do not lie in the heap"};
    }
    long long total = 0;
    for (std::size_t index = 0; index < count; ++index)
    {
        total += numbers[index];
    }
    return total;
}
```

Copy heap data out before you check it
([what your application must do](../../SECURITY.md#what-your-application-must-do)), unless no check rests on it. The
sum checks no value. heap_proxy's `textLength()` keeps each read in the segment whatever the peer writes meanwhile, and
its callers use the length only to bound their reads:

<!-- snippet: examples/heap_proxy/peer.cpp#text-length -->
```cpp
std::size_t textLength(const mpcabi::heap::SharedHeap& heap, const char* const text) noexcept
{
    if (!heap.contains(text))
    {
        return SIZE_MAX;
    }
    const std::uintptr_t offset =
        reinterpret_cast<std::uintptr_t>(text) - reinterpret_cast<std::uintptr_t>(heap.fixedBaseAddress());
    const std::size_t segmentEnd = ((offset / heap.segmentBytes()) + 1U) * heap.segmentBytes();
    const void* const end = std::memchr(text, '\0', segmentEnd - offset);
    return (end == nullptr) ? SIZE_MAX : static_cast<std::size_t>(static_cast<const char*>(end) - text);
}
```

A segment that the owner added after the receiver opened the heap is mapped on the first access from user code, but
not by a system call: call `refresh()` before you pass heap memory to one
([sharp bit 14](../sharp-bits.md#14-system-calls-on-heap-memory-this-process-has-not-mapped-yet)). A callback handler
checks a pointer with `CallbackCall::resolve()` ([callbacks](callbacks.md)).

## Free it

Free a block with `free` in any process that maps the heap; the tutorial's vector frees its numbers when it ends. A
pointer that is not a live allocation is undefined behavior, except in the cases that `free` notices, so check a pointer
from another process first, as the owner of heap_proxy does:

<!-- snippet: examples/heap_proxy/peer.cpp#free-text -->
```cpp
int free_text(char* const text) noexcept
{
    // heap() returns the SharedHeap that ServerHeap wraps, which has contains().
    if (!gOwnerHeap->heap().contains(text))
    {
        return -1;
    }
    gOwnerHeap->free(text);
    return 0;
}
```

## Recreate the heap after its owner died

A peer keeps the segments it mapped, but no process can add one. To start again, close the heap in every peer, then
create it in a new owner. On Linux an owner that crashed leaves its names behind: remove `/dev/shm/<name>.heap.*`
first, or `ServerHeap` throws `OsError` for a name in use. On Windows the names go with the last process that has the
heap open ([troubleshooting](../troubleshooting.md#heap-name-in-use)).

## Use it from C

The [C functions](../reference/c-api.md#core-set) return an `mpcabi_status`, except `mpcabi_heap_malloc` and
`mpcabi_heap_calloc`, which return NULL ([tests/docs/c_api.c](../../tests/docs/c_api.c)):

<!-- snippet: tests/docs/c_api.c#heap -->
```c
mpcabi_heap_handle* heap = NULL;
// 256 KiB in segments of 64 KiB, default options.
if (mpcabi_heap_create(name, 262144U, 65536U, 4U, NULL, &heap) != mpcabi_status_ok)
{
    fprintf(stderr, "%s\n", mpcabi_last_error_message());
    return 1;
}
// malloc returns NULL and leaves the status in the last error.
char* const text = mpcabi_heap_malloc(heap, sizeof "hello");
if (text == NULL)
{
    fprintf(stderr, "%s\n", mpcabi_last_error_message());
    (void)mpcabi_heap_close(heap);
    return 1;
}
memcpy(text, "hello", sizeof "hello");
const mpcabi_status freed = mpcabi_heap_free(heap, text);
(void)mpcabi_heap_close(heap);
return (freed == mpcabi_status_ok) ? 0 : 1;
```
