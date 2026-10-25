# Heap proxy example

Three processes around one shared heap. The owner creates the heap and allocates texts in it. The proxy, a client of
the owner, serves `foo()`. The client calls `foo()` through the proxy. Each runs [peer.cpp](peer.cpp) in its role.

## What it shows

- The owner creates the heap before its `Server`: 256 KiB in segments of 64 KiB, which only the owner adds.
- The client passes `foo()` a string in the call and a pointer to a text in the heap. The proxy checks that the text
  lies in the heap and ends in its segment, has the owner allocate another text, and passes it to the client's
  callback, which runs on the client's thread that waits in `foo()`.
- `foo()` is `noexcept` and calls the owner through `noexcept` function pointers: once the owner is gone, it returns
  `HEAP_PROXY_OWNER_FAILED` ([common.h](common.h)), from the policy value and the last error.
- [ipc_traits.hpp](ipc_traits.hpp): a string that travels in the call, whose receiver checks its size and terminator.
- Owner and proxy stop on a client's `stop`, on Ctrl+C and on SIGTERM, and free their state after `run()` returned.

Every process that opens the heap can read and change all of it ([trust model](../../SECURITY.md#trust-model)).

## Build and run

With mpcabi built into `build/start` as in [getting started](../../docs/getting-started.md#build-mpcabi), start the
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

The client prints the text that its callback received, then what `foo()` returned, the bytes of the three texts:

<!-- snippet: examples/heap_proxy/expected_output.txt -->
```text
print_line: a text that the owner allocated
foo returned 87
```

An argument after the role replaces the prefix of the names, `mpcabi.heap_proxy`.

## Read next

[How to pass large data through the shared heap](../../docs/guides/shared-heap.md) walks through this code.
