# Minimal example

A server that serves `add` and `stop`, and a client that calls `add(40, 2)`, prints the result and calls `stop`. Both
take the endpoint as their argument, `mpcabi.minimal` by default.

## What it shows

- [server.cpp](server.cpp): a `FunctionCollection` of two functions, the `Server` that serves it, and a server
  function that stops the server.
- [client.cpp](client.cpp): `connect()`, function pointers from `Client::get()`, and the `RpcError` of a failure.
- [CMakeLists.txt](CMakeLists.txt): built on its own, the project finds an installed mpcabi with `find_package`.

`add` receives its arguments as the client wrote them; a server checks what it receives
([trust model](../../SECURITY.md#trust-model)).

## Build and run

Build mpcabi into `build/start` as [getting started](../../docs/getting-started.md#set-up) does. From the root of
the sources, start the server in one terminal:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_minimal_server
```

Run the client in another:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_minimal_client
```

It prints:

<!-- snippet: examples/minimal/expected_output.txt -->
```text
40 + 2 = 42
```

## Read next

[Getting started](../../docs/getting-started.md#call-a-function-in-another-process) explains this code, and the [tutorial](../tutorial)
adds buffers and a callback.
