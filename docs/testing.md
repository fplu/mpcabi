# Testing

Tests are split per library target so each layer can be built and executed independently.

| CTest label | Executable | Primary target under test |
| --- | --- | --- |
| `os` | `mpcabi_os_tests` | `mpcabi::os` |
| `thread` | `mpcabi_thread_tests` | `mpcabi::thread` |
| `rpc` | `mpcabi_rpc_tests` | `mpcabi::rpc` |
| `heap` | `mpcabi_heap_tests` | `mpcabi::heap` |
| `c-abi` | `mpcabi_c_abi_contract_tests` | stable C ABI enum values and exported signatures |
| `rpc;heap;c-abi` | `mpcabi_negative_tests` | boundary misuse and failure-path regression tests |
| `multiprocess` | `mpcabi_multiprocess_tests` | real process-boundary RPC integration |

The per-library split keeps dependency creep visible. OS tests link only `mpcabi::os`; thread tests link `mpcabi::thread`; RPC tests link `mpcabi::rpc`; heap tests link `mpcabi::heap`. Multi-process tests are integration tests and intentionally sit outside the per-library split.

Run all tests:

```bash
ctest --test-dir build --output-on-failure
```

Run one library layer:

```bash
ctest --test-dir build -L os --output-on-failure
ctest --test-dir build -L thread --output-on-failure
ctest --test-dir build -L rpc --output-on-failure
ctest --test-dir build -L heap --output-on-failure
ctest --test-dir build -L c-abi --output-on-failure
ctest --test-dir build -L multiprocess --output-on-failure
```

Current coverage areas:

- OS shared memory, reopen, move, event, reset, virtual-address reservation, and fixed-address mapping primitives;
- thread TLS context, process-shared mutex, condition variable, notify-one, notify-all, and event wrappers;
- RPC stack serialization, bounds, type registry, callback stub registration, queue-capacity mismatch, unknown-function failure, stack overflow, value calls, custom buffer copy-back, materialized callbacks, nested reentrant dispatch, dynamic server-session reaping, and multi-client sessions;
- heap allocation, free, calloc, overflow, invalid creation parameters, strict owner creation, duplicate owner rejection, segment growth, exhaustion, enum last-error mapping, invalid C ABI handles, block reuse/coalescing, C++17 allocator, C ABI, fault-hook guard, fixed-address mapping, multiple heap windows, and multi-page committed ranges;
- ABI-contract freezing for stable C enum values and exported C function signatures.

The repository includes a small GoogleTest-compatible shim so the tests can run offline.

## Multi-process test harness

`mpcabi_multiprocess_tests` launches `mpcabi_multiprocess_peer` as separate server and client processes. The common test body is platform-independent. Process creation and termination are isolated in `tests/support/process.hpp`, with POSIX and Windows implementations in separate translation units.

Covered process-boundary flows:

- value calls, mutable buffer copy-back, and materialized callbacks across real processes;
- nested reentrant materialized callback plus remote call across real processes;
- concurrent clients accepted through one listener endpoint into dedicated sessions;
- many sequential client processes against one long-lived server;
- concurrent connect/disconnect churn;
- a client that dies while holding a session queue mutex, while another client still connects and completes work.


## Multi-process fault-handler tests

`mpcabi_multiprocess_tests` launches a peer process that owns a fixed-address heap and a second peer that reserves the same virtual window without mapping the segment. The client then reads a raw pointer inside the committed segment. The resulting access fault is handled by `FaultMappingGuard`, which maps the segment and lets the load resume. A negative peer intentionally faults outside every registered heap window and must terminate with a non-zero status.

## Linux fault backend matrix

The default Linux backend is `userfaultfd`. Run the suite once per Linux fault backend when validating both the production path and the fallback path:

```bash
cmake -S . -B build_uffd -DMPCABI_BUILD_TESTS=ON
cmake --build build_uffd
ctest --test-dir build_uffd --output-on-failure

cmake -S . -B build_signal -DMPCABI_BUILD_TESTS=ON -DMPCABI_LINUX_FAULT_BACKEND=signal
cmake --build build_signal
ctest --test-dir build_signal --output-on-failure
```

If `userfaultfd` is unavailable on the host, the fault-specific multiprocess client exits with the unsupported-backend sentinel code, and the test treats that as a supported host limitation.

## Hardening coverage

The test suite includes checks for invalid object names, C ABI enum last-error storage, allocator invariant checking, allocation/free stress sequences, shared-memory create-new/open-existing behavior, size mismatch rejection, strict heap ownership, version/layout mismatch, session reaping, and connection churn. Multi-process RPC, fixed-address shared heap, proxy-server heap delegation, and fault-mapping tests remain in the common test body with only process launch isolated per OS.

## Publication validation

The release gate includes GCC and Clang Debug/Release builds with warnings-as-errors, the Linux signal backend, sanitizer CI, MSVC Debug/Release, installation, and an independent installed-package consumer. On Windows, `scripts/run-windows-full-tests.ps1` runs the complete MSVC gate and supports repeated Release passes for timing-sensitive IPC/shutdown coverage.

Synchronization regressions must remain externally bounded by CTest timeouts; a deadlock is a test failure, not an unbounded CI wait. See [Synchronization and shutdown](synchronization.md).
