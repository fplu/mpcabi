# Documentation

mpcabi calls functions in another process on the same machine, through shared memory.

## Start here

- [Getting started](getting-started.md): how do I build mpcabi and call a function in another process?
- [How to run a library in another process](guides/wrap-a-c-api.md): how do I move a library into another process
  without changing its callers?
- [How to pass large data through the shared heap](guides/shared-heap.md): how do I pass data without copying it?
- [How to handle errors](guides/handle-errors.md): how does a failure reach my code, and how do I recover?
- [Examples](../examples/README.md): which programs can I run, and what does each one show?
- [Sharp bits](sharp-bits.md): which behaviors surprise C++ programmers new to mpcabi?
- [Frequently asked questions](faq.md): is mpcabi a network RPC library, a sandbox, usable from C?
- [Troubleshooting](troubleshooting.md): what does this error mean, and how do I fix it?

## How-to guides

- [How to run a library in another process](guides/wrap-a-c-api.md)
- [How to pass a buffer and get results back](guides/pass-buffers.md)
- [How to pass large data through the shared heap](guides/shared-heap.md)
- [How to receive callbacks from the server](guides/callbacks.md)
- [How to handle errors](guides/handle-errors.md)
- [How to stop a server and close a client](guides/shutdown.md)
- [How to let other users and sessions connect](guides/permissions.md)
- [How to use mpcabi from shared libraries and C facades](guides/shared-libraries.md)
- [How to add mpcabi to a CMake project](guides/cmake-integration.md)

## Concepts

- [Architecture](concepts/architecture.md): how do a server and its clients share memory, and what does a connection
  cost?
- [Threading](concepts/threading.md): which thread runs each call and callback, and how do connections end?
- [Payload model](concepts/payload-model.md): when does data travel with a call, and when through the shared heap?
- [Fault mapping](concepts/fault-mapping.md): how does a process map heap segments that another process created?

## Reference

- [C++ API](reference/api.md): which header declares what, and which types come first?
- [Errors](reference/errors.md): what does each error code mean, and what should my program do?
- [C API](reference/c-api.md): which C functions exist, and how do they report a failure?
- [CMake](reference/cmake.md): which options, targets and presets does the build offer?
- [Limits](reference/limits.md): which limits apply, with which defaults and ranges?
- [Platforms](reference/platforms.md): which systems and compilers work, and how do Windows and Linux differ?
- [Compatibility](reference/compatibility.md): what may a release change, and how do processes check their versions?
- [What damages a shared heap or a connection](how-to-corrupt.md): what can other processes and the system do outside
  the API, and how do I prevent it?
- [API reference](https://fplu.github.io/mpcabi/): what does each public declaration do? It
  [builds](reference/api.md#building-the-api-reference) from the headers too.

## For contributors

- [Contributing](../CONTRIBUTING.md): what does a change need?
- [Synchronization](internals/synchronization.md): which states and locks does the transport have, and what must a
  change keep?
- [Testing](internals/testing.md): how are the tests organized, and how do I add one?
- [Tooling](internals/tooling.md): which format, tidy, coverage and documentation checks run?
- [How to release mpcabi](internals/releasing.md)

## Project

- [README](../README.md): what is mpcabi, and how fast is it?
- [Changelog](../CHANGELOG.md): what changed in each release?
- [Security policy](../SECURITY.md): how do I report a vulnerability, and what does mpcabi check?
- [Benchmarks](../benchmarks/README.md): what do the numbers measure, and how do I run them?
- [License](../LICENSE): MIT.
