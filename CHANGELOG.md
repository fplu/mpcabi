# Changelog

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow
[Semantic Versioning](https://semver.org/spec/v2.0.0.html): while the major version is 0, a minor release may change
the API, the wire protocol and the heap layout ([compatibility](docs/reference/compatibility.md)).

## [Unreleased]

### Added

- A failed call through a `noexcept` function pointer reports the failure through the C prototype's own convention.
  `rpc::FailureValue<E>` gives an error type, an enum, a class or a pointer to one, the value that a failed call
  returns and writes through each non-null `E*` parameter. `Client::get<T>(name, standIn)` and `getManual()` take a
  stand-in of type `T`, whose result a failed call returns, for `int` statuses and `errno`.
- `Client::get<T>(name, timeout)` and `get<T>(name, timeout, standIn)`: a timeout of 1 ms to 1 h for the calls through
  one function pointer. A call that waits longer fails with `TransportError` (`Timeout`) and closes the `Client`; the
  server function runs on. Without a timeout, a call still waits without a time limit.

## [0.1.0] - 2026-10-25

The first public release.

**Compatibility.** The wire protocol is version 5 and the heap layout version 3. `find_package(mpcabi 0.1)` accepts
only 0.1.x. Every module of a process, and every process that connects to another or shares a heap, needs the same
limits.

### Added

- `rpc::Client`, made by `rpc::connect()` with `ConnectOptions`, and `rpc::Server`, which serves a copy of an
  `rpc::FunctionCollection` with `ServerOptions`. `Client::get<T>()` returns a function pointer per connection and
  name.
- `noexcept` function pointer types: a failed call returns `rpc::CallbackPolicy<T>::onFailure()` and sets the last
  error.
- A signature fingerprint in every call: the server refuses a call whose parameter count, transfer kinds, sizes,
  alignments, pointers or floating-point types differ from the bound function's, and names the function.
- Callbacks that a server keeps and calls later from any thread: `rpc::CallbackStubSet` in
  `ServerOptions::callbackStubs`, `Client::registerCallback()`, `registerCallbackWithGuard()` with
  `rpc::CallbackGuard`, and `unregisterCallback()`. `CopyCString` copies the strings of the parameters that it names,
  and `CallbackCall` gives handlers `copyCString()`, `copyBuffer()`, `resolve()` and `raw()`.
- `ServerOptions::onConnect`, `onDisconnect` and `onCallbackReleased`, `rpc::currentConnection()`, `ServerStats` and
  `ClientStats`.
- `ThreadOptions` for the threads of a `Server` and a `Client`: stack size, and start and exit hooks.
- `rpc::ManualCall` and `Client::getManual()`, with `push()`, `pushArray()`, `pushCString()`, `pushOutput()` and
  `invoke()`; a server function reads the data with `rpc::currentStackPointer()` and `currentCString()`.
- `rpc::RemoteError`, `RpcError::code()`, and the public last error of `<mpcabi/last_error.hpp>`: `LastErrorCode`,
  whose values are those of the C `mpcabi_status`, `lastErrorCode()`, `lastErrorMessage()` and `clearLastError()`.
- `mpcabi::version()`, and in C `mpcabi_version()`, `MPCABI_VERSION_NUMBER` and `mpcabi_protocol_version()`.
- `HeapOptions` for `ServerHeap` and `ClientHeap`: namespace and permissions, fixed base address and open timeout;
  `refresh()`, `segmentCapacity()` and `maxAllocationBytes()`.
- `<mpcabi/c_api.h>`: every fallible C function returns an `mpcabi_status` and sets its out-parameters to null or 0
  when it fails, except `mpcabi_heap_malloc()` and `mpcabi_heap_calloc()`, which return null. Limit queries. The
  headers compile as C99.
- `os::ObjectAccess` for the objects of servers, clients and heaps: the Windows `Local\` or `Global\` namespace, an
  SDDL, and POSIX permission bits applied exactly. A process that opens an existing Windows object asks only for the
  rights that it uses, so an SDDL can grant peers `GR|GW|GX`.
- `os::ErrorKind`, `os::Error::kind()` and `nativeCode()`; POSIX messages end with `(errno <n>)`.
- `thread::SharedWaitWord`, a futex-style word on Linux with events on Windows; `thread::LockResult`, which
  `SharedMutexRef::lock()` returns: `Acquired`, `OwnerDied` or `Poisoned`; `os::LivenessToken`, `os::PeerWatch`,
  `thread::waitForDoorbellOrPeer()` and `os::currentProcessIdentity()`.
- A cache option for each limit, checked at configure time; `<mpcabi/config.hpp>` stops a file that defines a limit
  with another value.
- Shared builds with `BUILD_SHARED_LIBS` and `<mpcabi/export.h>`, a pkg-config file on Linux, CPack packages, CMake
  presets and CI workflows.
- The options `MPCABI_WARNINGS_AS_ERRORS`, `MPCABI_ENABLE_DEV_TARGETS`, `MPCABI_ALLOW_UNTESTED_ARCHITECTURE`,
  `MPCABI_SANITIZE`, `MPCABI_BUILD_BENCHMARKS`, `MPCABI_REQUIRE_PYTHON_TEST`, `MPCABI_POSIX_PRIORITY_INHERITANCE` and
  `MPCABI_BUILD_DOCS`, which builds the API reference.
- The examples `minimal`, `tutorial`, `vector_math`, `heap_proxy` and `c_facade`, a C facade over the C++ client that C
  programs and Python's ctypes load.
- Documentation: getting started, sharp bits, guides, concepts, reference pages and troubleshooting.

[Unreleased]: https://github.com/fplu/mpcabi/compare/v0.1.0...HEAD
[0.1.0]: https://github.com/fplu/mpcabi/releases/tag/v0.1.0
