# Tutorial example

The pair that [getting started](../../docs/getting-started.md) runs: the minimal server and client plus five calls.
Both take the endpoint as their argument, `mpcabi.tutorial` by default, which also names the heap.

## What it shows

- `sum`: the client copies an array into the call with `Client::getManual()` and `ManualCall::pushArray()`, and the
  server reads it with `currentStackPointer()`.
- `squares`: the client reserves its buffer in the call with `ManualCall::pushOutput()`; mpcabi copies the server's
  values back.
- `sum_in_heap`: the server creates a shared heap, which the client opens before it connects. The client passes it a block
  that it allocated with `malloc` and frees after the call, then the numbers of a vector that `SharedHeapAllocator`
  keeps in the heap; each call carries only an address.
- `count`: the server calls the stub that runs the client's handler, registered with `registerCallbackWithGuard()`;
  `ServerOptions::callbackStubs` holds one stub of `OnNumber`.

The server gets what the client sent, unchecked by mpcabi ([trust model](../../SECURITY.md#trust-model)).

## Build and run

With mpcabi built into `build/start` as in [getting started](../../docs/getting-started.md#set-up), run the
server and the client from the root of the sources, each in a terminal of its own:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_tutorial_server
```

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_tutorial_client
```

It prints one line per call:

<!-- snippet: examples/tutorial/expected_output.txt -->
```text
40 + 2 = 42
sum of 1 2 3 4 = 10
squares: 1 4 9 16
sum of 1 2 3 4 in a heap block = 10
sum of 1 2 3 4 in the heap = 10
count to 3: 1 2 3
```

## Read next

The guides go further: [buffers](../../docs/guides/pass-buffers.md),
[the shared heap](../../docs/guides/shared-heap.md) and [callbacks](../../docs/guides/callbacks.md).
