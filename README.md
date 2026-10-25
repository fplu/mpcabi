# mpcabi

[![ci](https://github.com/fplu/mpcabi/actions/workflows/ci.yml/badge.svg)](https://github.com/fplu/mpcabi/actions/workflows/ci.yml)

mpcabi is a C++17 library for Windows and Linux that calls functions in another process on the same machine, through
shared memory: the client calls ordinary function pointers with C-ABI-shaped signatures, and the server runs the
functions. Use it to run a library in a process of its own, so that its crash fails your calls instead of ending your
program, or to share one instance of it among processes. It is not a network RPC library, a sandbox or an
authentication layer: it forwards arguments, buffers and pointers unchecked and validates only its own metadata
([trust model](SECURITY.md#trust-model)).

## Example

The server binds functions by name and serves them until a client calls `stop`
([examples/minimal/server.cpp](examples/minimal/server.cpp)):

<!-- snippet: examples/minimal/server.cpp#server-main -->
```cpp
mpcabi::rpc::FunctionCollection functions;
functions.bind("add", &add);
functions.bind("stop", &stop);
mpcabi::rpc::Server server{endpoint, functions}; // clients can connect from here on
publish(server);                                 // stop() calls requestStop() on it
server.run(); // returns once the server stopped and every client disconnected
```

The client connects, calls `add` in the server process and stops the server
([examples/minimal/client.cpp](examples/minimal/client.cpp)):

<!-- snippet: examples/minimal/client.cpp#client-main -->
```cpp
try
{
    // Waits up to 10 s for the server to start.
    mpcabi::rpc::Client client = mpcabi::rpc::connect(endpoint);
    const auto add = client.get<int (*)(int, int)>("add");
    const auto stop = client.get<void (*)()>("stop");
    std::printf("40 + 2 = %d\n", add(40, 2)); // add() runs in the server process
    stop();
}
catch (const mpcabi::rpc::RpcError& error)
{
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
```

It prints:

<!-- snippet: examples/minimal/expected_output.txt -->
```text
40 + 2 = 42
```

[Getting started](docs/getting-started.md) builds and runs it.

## Features

- Typed function pointers: `client.get<int (*)(int, int)>("add")` returns a pointer that runs `add` in the server,
  which refuses a call whose signature fingerprint differs from the bound function's.
  <!-- test: RpcErrors.SignatureMismatchFailsWithProtocolMismatch -->
- Each client thread that calls gets a server thread of its own, so the calls of one client run at once.
  <!-- test: RpcThreads.EachClientThreadKeepsAServerThreadOfItsOwn -->
- Callbacks: the server calls functions of the client, on the client thread that waits in a call to the server, or on
  a thread of the client outside one. <!-- test: RpcCallbacks.HandlerRunsOnTheThreadWhoseCallFiresIt -->
  <!-- test: RpcCallbacks.KeptPointerRunsOnACallbackThreadInFiringOrder -->
- Buffers copied into a call, and output buffers that mpcabi copies back to the caller.
  <!-- test: RpcTraits.CopyBackReachesTheCaller -->
- A shared heap mapped at the same address in every process, so a pointer into it means the same in each and large
  data needs no copy. <!-- test: MultiprocessSharedHeap.ExchangesRawPointersAllocatedByBothProcesses -->
- A waiting call sleeps in the kernel, and fails with `TransportError` when the server process dies: at once on
  Windows, at the next liveness check on Linux, once per second by default.
  <!-- test: TransportMultiprocess.BlockedCallFailsWhenTheServerIsKilledAndNotReaped -->
- A C99 API for the shared heap, the last error and the library version.
  <!-- test: SharedHeapCApi.CreateAllocateFreeClose --> <!-- test: CAbiContract.LastErrorReportsEveryCode -->
- A static or a shared library; a C facade over the C++ client serves C programs and Python's ctypes
  ([examples/c_facade](examples/c_facade)). <!-- test: SharedLibrary.PluginTrampolineFailureReachesTheCLastError -->
- Limits such as the function count, the name lengths and the nesting depth are CMake options of mpcabi
  ([limits](docs/reference/limits.md)). <!-- test: TransportNesting.DepthIsLimitedAndNamesTheOption -->

## Platforms

Windows 10 version 1803 or later and Linux, on x86-64 only; tested with MSVC 14.44, GCC 13.3 and Clang 18.1, and CMake
3.25 or later ([platforms](docs/reference/platforms.md)).

## Performance

Mean time of one call in microseconds, measured in the client; the last row counts calls per second. Both versions ran
on one AMD Ryzen 7 5800X, 0.17.2 (the last private release) on 2026-10-06 and 0.1.0 on 2026-10-25: Windows 11 with
MSVC 19.44, and WSL2 Ubuntu 24.04, kernel 6.6, with GCC 13.3 and the signal fault backend unless the column names
userfaultfd.

| Case | Windows 0.17.2 | Windows 0.1.0 | Linux 0.17.2 | Linux 0.1.0 | Linux 0.1.0, userfaultfd |
|---|---:|---:|---:|---:|---:|
| `noop()` | 15527.29 | 7.22 | 1163.94 | 60.88 | 59.25 |
| `add(int, int)` | 15375.08 | 10.33 | 1162.49 | 59.57 | 58.40 |
| copy 32 KiB into the call | 15494.65 | 23.52 | 1167.53 | 69.98 | 64.80 |
| sum 16 MiB in the shared heap | 15472.76 | 4179.99 | 2733.60 | 1803.10 | 1750.56 |
| call with one nested callback | 45839.07 | 21.38 | 2310.32 | 118.53 | 118.29 |
| connect and disconnect | 2400.91 | 386.57 | 1147.98 | 740.47 | 730.93 |
| `add` from 8 threads with a connection each, calls/s | 655 | 526669 | 6421 | 827718 | 872787 |

[benchmarks/README.md](benchmarks/README.md) has the other cases, the method and how to run them.

## Use it in your project

Find an installed mpcabi with CMake and link `mpcabi::rpc`
([getting started](docs/getting-started.md#use-mpcabi-in-your-own-project) installs one):

<!-- snippet: examples/minimal/CMakeLists.txt#find-package -->
```cmake
if(NOT TARGET mpcabi::rpc) # mpcabi's own build defines it
    find_package(mpcabi 0.1 CONFIG REQUIRED)
endif()
target_link_libraries(mpcabi_minimal_server PRIVATE mpcabi::rpc)
target_link_libraries(mpcabi_minimal_client PRIVATE mpcabi::rpc)
```

Or build it with your project:

<!-- illustrative -->
```cmake
include(FetchContent)
FetchContent_Declare(mpcabi GIT_REPOSITORY https://github.com/fplu/mpcabi.git GIT_TAG v0.1.0)
FetchContent_MakeAvailable(mpcabi)
target_link_libraries(your_target PRIVATE mpcabi::rpc)
```

[How to add mpcabi to a CMake project](docs/guides/cmake-integration.md) covers `add_subdirectory`, the options,
shared builds and pkg-config.

## Documentation

[The documentation](docs/README.md) starts with getting started and the sharp bits. The
[API reference](https://fplu.github.io/mpcabi/) documents every public declaration.

## Contributing

[CONTRIBUTING.md](CONTRIBUTING.md) gives the rules for changes; [SECURITY.md](SECURITY.md) says how to report a
vulnerability.

## License

[MIT](LICENSE).
