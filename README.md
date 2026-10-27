# mpcabi

[![ci](https://github.com/fplu/mpcabi/actions/workflows/ci.yml/badge.svg)](https://github.com/fplu/mpcabi/actions/workflows/ci.yml)

mpcabi (multi-process C ABI) is a C++17 library for Windows and Linux that makes calling a function in another process
on the same machine look and behave like a local call. The client calls an ordinary function pointer with the
function's own signature; the call goes through shared memory, and the server process runs the function
([architecture](docs/concepts/architecture.md#server-and-client)). A plain `T*` argument stays valid in the server when
it points into the shared heap, which every process maps at the same address, so large data crosses without a copy
([why a fixed address](docs/concepts/payload-model.md#why-a-fixed-address)). Threads behave as in one process: each
client thread calls through a server thread of its own, and a callback during a call runs on the calling thread
([threading](docs/concepts/threading.md#thread-map)).

Use it to run a library in a process of its own, so that a crash of the library fails your calls instead of ending your
program, or to share one instance of a library among processes. It is not a network RPC library, a sandbox or an
authentication layer: it passes arguments and pointers on as they are and checks only its own data
([trust model](SECURITY.md#trust-model)).

## Setup

x86-64 Windows 10 version 1803 or later and Linux, with CMake 3.25 or later ([platforms](docs/reference/platforms.md)).

With mpcabi installed:

<!-- snippet: tests/config/consumer/CMakeLists.txt#find-package -->
```cmake
find_package(mpcabi 0.1 CONFIG REQUIRED)
target_link_libraries(mpcabi_config_consumer PRIVATE mpcabi::rpc)
```

Or build it with your project:

<!-- illustrative -->
```cmake
include(FetchContent)
FetchContent_Declare(mpcabi GIT_REPOSITORY https://github.com/fplu/mpcabi.git GIT_TAG v0.1.0)
FetchContent_MakeAvailable(mpcabi)
target_link_libraries(your_target PRIVATE mpcabi::rpc)
```

[CMake integration](docs/guides/cmake-integration.md) covers `add_subdirectory`, the options, shared builds and
pkg-config. [Getting started](docs/getting-started.md#set-up) builds mpcabi and its examples from a clone.

## Features

[Getting started](docs/getting-started.md) answers these questions in this order:

- **How do I run a library in its own process?** Bind its functions by name in a server process and call them by
  value through function pointers in the client
  ([getting started](docs/getting-started.md#call-a-function-in-another-process)).
  <!-- test: MinimalExample.PrintsTheSumAndStopsTheServer -->
- **How do I pass data by pointer?** A pointer passes only its address: copy the buffer into the call or out of it,
  up to 64 KiB by default ([getting started](docs/getting-started.md#pass-a-buffer)).
  <!-- test: TutorialExample.PrintsEachStep -->
  <!-- test: DocPassBuffers.DataBeyondTheStackFailsUntilTheServerRaisesIt -->
- **How can I improve performance?** Keep the data in the shared heap: a call passes a pointer to it, not a copy
  ([getting started](docs/getting-started.md#improve-performance-with-the-shared-heap)).
  <!-- test: MultiprocessSharedHeap.ExchangesRawPointersAllocatedByBothProcesses -->
- **How do I handle a failure of the mpcabi layer, such as a server crash?** The call throws `TransportError`, or,
  through a `noexcept` pointer, reports it as the C API reports its own errors: in the result, a parameter or both
  ([getting started](docs/getting-started.md#handle-a-failure-of-the-mpcabi-layer)).
  <!-- test: MultiprocessRpc.StandInReportsAServerThatDiedDuringTheCall -->
- **How do I stop waiting for a server that hangs?** Give the function pointer a timeout: past it, a call fails as on
  a crash and closes the `Client` ([getting started](docs/getting-started.md#give-a-call-a-timeout)).
  <!-- test: RpcTimeout.NoexceptPointerReportsTheTimeoutThroughItsStandInOrFailureValue -->

Advanced:

- **How do I let the server call me back?** Register a handler on a stub that the server declares and pass it in a call
  ([getting started](docs/getting-started.md#let-the-server-call-you-back)).
  <!-- test: DocCallbacks.HandlerRunsDuringTheCallOnTheCallingThread -->
- **How do I keep a C++ container in the heap?** Give it a `SharedHeapAllocator`: its elements then lie in the heap
  ([getting started](docs/getting-started.md#keep-a-c-container-in-the-heap)).
  <!-- test: SharedHeap.SupportsCpp17Allocator -->

Also:

- Calls from several threads of one client run in parallel, each on a server thread of its own.
  <!-- test: RpcThreads.EachClientThreadKeepsAServerThreadOfItsOwn -->
- A waiting call sleeps in the kernel, and fails with `TransportError` when the server process dies: at once on
  Windows, at the next liveness check on Linux, once per second by default.
  <!-- test: TransportMultiprocess.BlockedCallFailsWhenTheServerIsKilledAndNotReaped -->
- A C99 API for the shared heap, the last error and the library version.
  <!-- test: SharedHeapCApi.CreateAllocateFreeClose --> <!-- test: CAbiContract.LastErrorReportsEveryCode -->
- A static or a shared library. Calls need C++: C programs and Python's ctypes call a C facade that you write over the
  C++ client, as [examples/c_facade](examples/c_facade) does.
  <!-- test: SharedLibrary.PluginTrampolineFailureReachesTheCLastError -->
- Limits such as the function count, the name lengths and the nesting depth are CMake options of mpcabi
  ([limits](docs/reference/limits.md)). <!-- test: TransportNesting.DepthIsLimitedAndNamesTheOption -->

## Performance

Mean time of one call in microseconds, measured in the client; the last row counts calls per second. 0.1.0 ran on one
AMD Ryzen 7 5800X on 2026-10-25: Windows 11 with MSVC 14.44, and Ubuntu 24.04 in WSL2, kernel 6.6, with GCC 13.3 and
the Linux fault backend that the column names.

| Case | Windows | WSL2, signal | WSL2, userfaultfd (default) |
|---|---:|---:|---:|
| `noop()` | 7.22 | 60.88 | 59.25 |
| `add(int, int)` | 10.33 | 59.57 | 58.40 |
| copy 32 KiB into the call | 23.52 | 69.98 | 64.80 |
| sum 16 MiB in the shared heap | 4179.99 | 1803.10 | 1750.56 |
| call with one nested callback | 21.38 | 118.53 | 118.29 |
| connect and disconnect | 386.57 | 740.47 | 730.93 |
| `add` from 8 threads with a connection each, calls/s | 526669 | 827718 | 872787 |

[benchmarks/README.md](benchmarks/README.md) has the other cases, why calls take longer in WSL2, the method and how to
run them.

## Documentation

[The documentation](docs/README.md) starts with getting started and the sharp bits. The
[API reference](https://fplu.github.io/mpcabi/) documents every public declaration.

## Contributing

[CONTRIBUTING.md](CONTRIBUTING.md) gives the rules for changes; [SECURITY.md](SECURITY.md) says how to report a
vulnerability.

## License

[MIT](LICENSE).
