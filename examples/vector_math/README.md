# Vector math example

A C-style API of files of 32-bit values, [vector_math.hpp](vector_math.hpp), with two implementations: a local one that
calls the engine in the process, and a remote one that calls the same engine in a server process through mpcabi. The
same [client.cpp](client.cpp) runs with each.

## What it shows

- [server.cpp](server.cpp): files under 64-bit ids that belong to the connection that opened them; an id that the
  caller did not open, or closed, fails, and `onDisconnect` closes what a client left open. Each wire function returns
  a status instead of letting an exception out. The server frees what its functions use only after `run()` returned,
  and stops when a client calls `stop`, on Ctrl+C and on SIGTERM ([examples/common](../common)).
- [vector_math_wire.hpp](vector_math_wire.hpp): the wire functions as `noexcept` pointer types, whose failed calls
  return `Status::CallFailed`; values that travel in the call, and results that come back by copy-back.
- [vector_math_remote.cpp](vector_math_remote.cpp): the remote API throws the engine's exception types again, rethrows
  what a callback threw once the call returned, and keeps its state in an object between `initialize()` and the
  required `shutdown()`. `load_range()` returns memory of the server's shared heap, which `free_range()` frees in the
  client.

The server gets ids, sizes and strings as the client wrote them, and checks them
([trust model](../../SECURITY.md#trust-model)).

## Build and run

Build mpcabi into `build/start` as [getting started](../../docs/getting-started.md#build-mpcabi) does. From the root of
the sources, run the local client:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_vector_math_local_example
```

Then start the server in one terminal and the remote client in another, which stops the server once it is done:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_vector_math_remote_server
```

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_vector_math_remote_client_example
```

Each client prints:

<!-- snippet: examples/vector_math/expected_output.txt -->
```text
vector math scenario passed
```

The server and the remote client take an endpoint and a heap name as arguments, `mpcabi.vector_math` and
`mpcabi.vector_math.heap` by default.

## Read next

[How to run a C library in another process](../../docs/guides/wrap-a-c-api.md) walks through this code.
