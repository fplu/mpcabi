# How to pass large data through the shared heap

The code comes from the [heap_proxy example](../../examples/heap_proxy), where a client passes the proxy a text in the
heap of a third process, the owner.

## Create the heap in the owner

Create the heap with `ServerHeap` before the `Server`, so that it exists for every client that connected
([main types](../reference/api.md#main-types), [peer.cpp](../../examples/heap_proxy/peer.cpp)):

<!-- snippet: examples/heap_proxy/peer.cpp#owner-main -->
```cpp
int runOwner(const Names& names)
{
    examples::StopSignals stopSignals; // before anything starts a thread
    gStopSignals = &stopSignals;
    // Sizes are multiples of the page size: 64 KiB is one for pages of up to 64 KiB.
    mpcabi::heap::ServerHeap heap{names.heap.c_str(), 256U << 10U, 64U << 10U, 4U};
    gOwnerHeap = &heap;
    rpc::FunctionCollection functions;
    functions.bind("allocate_text", &allocate_text);
    functions.bind("free_text", &free_text);
    functions.bind("stop", &stop_owner);
    rpc::Server server{names.owner.c_str(), functions};
    stopSignals.run(server);
    return EXIT_SUCCESS;
}
```

The heap reserves its whole window at once, and the owner adds segments as its allocations need them, up to the maximum
count. Sizes that are not multiples of the page size make `ServerHeap` throw `HeapError` (`InvalidArgument`), and an
unavailable fault backend makes it throw `OsError` ([fault mapping](../concepts/fault-mapping.md)).

## Open it in the peer

Open the heap by name with `ClientHeap`, which maps it at the owner's address. If the owner runs already, open the heap
before you connect: `connect()` maps the connection's objects wherever the system chooses, one of them can take the
heap's range, and `ClientHeap` then throws `HeapError` (`OsError`)
([sharp bit 15](../sharp-bits.md#15-open-a-heap-before-you-connect)). If both start together, connect first:

<!-- snippet: examples/heap_proxy/peer.cpp#open-heap -->
```cpp
// connect() waits for the proxy, which starts its Server once it opened the owner's heap.
rpc::Client proxy = rpc::connect(names.proxy.c_str());
mpcabi::heap::ClientHeap heap{names.heap.c_str()};
```

## Allocate and fill a block

`malloc` returns a block in one segment, or null with the reason in the last error; it never throws
([errors](../reference/errors.md#error-contract)). A peer's `malloc` never adds a segment, so it fails with `Exhausted`
once the existing segments are full:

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

The owner allocates the same way, adding a segment when none has room:

<!-- snippet: examples/heap_proxy/peer.cpp#allocate-text -->
```cpp
// A copy of `text` in the heap; null when the heap has no room, since malloc returns null instead of throwing.
char* allocate_text(const HeapProxyStackString text) noexcept
{
    char* const copy = static_cast<char*>(gOwnerHeap->malloc(text.size + 1U));
    if (copy != nullptr)
    {
        std::memcpy(copy, text.data, text.size + 1U);
    }
    return copy;
}
```

## Pass the pointer

Pass the block's address as a pointer argument: it travels as an address and means the same in every process that maps
the heap. The receiver gets what the sender wrote, so check that the pointer lies in the heap and bound each read by the
end of its segment ([trust model](../../SECURITY.md#trust-model)):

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
([sharp bit 19](../sharp-bits.md#19-system-calls-on-heap-memory-this-process-has-not-mapped-yet)). A callback handler
checks a pointer with `CallbackCall::resolve()` ([callbacks](callbacks.md)).

## Free it

Free a block with `free` in any process that maps the heap. A pointer that is not a live allocation is undefined
behavior, except in the cases that `free` notices, so check a pointer from another process first:

<!-- snippet: examples/heap_proxy/peer.cpp#free-text -->
```cpp
int free_text(char* const text) noexcept
{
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
```
