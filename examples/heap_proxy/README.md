# Heap proxy example

Three processes around one shared heap. The owner creates the heap and allocates texts in it. The proxy, a client of
the owner, serves `measure_texts()`. The client calls `measure_texts()` through the proxy. Each runs
[peer.cpp](peer.cpp) in its role.

## What it shows

- The owner creates the heap before its `Server`: 256 KiB in segments of 64 KiB, which only the owner adds. The proxy
  and the client open it before they connect.
- The client passes `measure_texts()` a string in the call and a pointer to a text in the heap. The proxy checks that
  the text lies in the heap and ends in its segment, has the owner allocate another text, and passes it to the client's
  callback, which runs on the client's thread that waits in `measure_texts()`.
- `measure_texts()` is `noexcept` and calls the owner through `noexcept` function pointers: once the owner is gone, it
  returns `HEAP_PROXY_OWNER_FAILED` ([common.h](common.h)), from the policy value and the last error.
- [ipc_traits.hpp](ipc_traits.hpp): a string that travels in the call, whose receiver checks its size and terminator.
- Owner and proxy stop on a client's `stop`, on Ctrl+C and on SIGTERM, and free their state after `run()` returned.

Every process that opens the heap can read and change all of it ([trust model](../../SECURITY.md#trust-model)).

## Build and run

With mpcabi built into `build/start` as in [getting started](../../docs/getting-started.md#set-up), start the
owner and the proxy from the root of the sources, each in a terminal of its own:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_heap_proxy_peer owner
```

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_heap_proxy_peer proxy
```

Run the client in a third terminal. It stops the proxy, which stops the owner:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_heap_proxy_peer client
```

The client prints the text that its callback received, then what `measure_texts()` returned: the sum of the lengths of
the string in the call (29 bytes), of the client's text in the heap (27) and of the owner's text that the callback
printed (31):

<!-- snippet: examples/heap_proxy/expected_output.txt -->
```text
print_line: a text that the owner allocated
measure_texts returned 87
```

An argument after the role replaces the prefix of the names, `mpcabi.heap_proxy`.

## Read next

[How to pass large data through the shared heap](../../docs/guides/shared-heap.md) quotes parts of this code.
