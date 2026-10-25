# Testing

## Suites and labels

`ctest -L <label>` runs the tests of one label.

| Test | Labels | Suites |
|---|---|---|
| `mpcabi_os_tests` | `os` | `Os` |
| `mpcabi_thread_tests` | `thread` | `WaitWord`, `SharedMutex`, `Liveness` |
| `mpcabi_rpc_tests` | `rpc` | `Stack`, `Rpc`, `RpcErrors`, `RpcTraits`, `RpcManualCalls`, `RpcTrampolines`, `RpcMetadata`, `RpcSnippets` and the other suites of the API in one process |
| `mpcabi_rpc_thread_tests` | `rpc` | `RpcThreads`, `RpcCallbacks`, `RpcTeardown` |
| `mpcabi_rpc_alloc_tests` | `rpc` | `RpcAlloc`, with a replaced global `operator new` |
| `mpcabi_rpc_tslot_tests` | `rpc` | a build of the removed `get<T, TSlot>()`, which must fail with its `static_assert` |
| `mpcabi_transport_tests` | `rpc`, `transport` | `TransportConnect`, `TransportCalls`, `TransportLifecycle`, `TransportListener`, `TransportValidation` and the other transport suites |
| `mpcabi_transport_alloc_tests` | `rpc`, `transport` | `TransportAlloc`, with a replaced global `operator new` |
| `mpcabi_transport_multiprocess_tests` | `rpc`, `transport`, `multiprocess` | `TransportMultiprocess`, with `mpcabi_transport_peer` |
| `mpcabi_multiprocess_tests` | `rpc`, `heap`, `multiprocess` | `MultiprocessRpc`, `MultiprocessSharedHeap`, with `mpcabi_multiprocess_peer` |
| `mpcabi_heap_tests` | `heap` | `SharedHeap`, `SharedHeapApi`, `SharedHeapCApi`, `SharedHeapMapping`, `SharedHeapRecovery`, `SharedHeapValidation` and the other heap suites |
| `mpcabi_heap_multiprocess_tests` | `heap`, `multiprocess` | `MultiprocessSharedHeap`, `MultiprocessFaultMapping`, `SharedHeapCreation` and more, with `mpcabi_heap_peer` |
| `mpcabi_heap_crash_tests` | `heap`, `multiprocess` | `MultiprocessFaultCrash`, whose peers must die of an invalid access |
| `mpcabi_c_abi_contract_tests` | `c-abi` | `CAbiContract`, `CAbiValidation`, and the C headers compiled as C99 |
| `mpcabi_negative_tests` | `rpc`, `heap`, `c-abi` | `NegativeRpc`, `NegativeCAbi` |
| `mpcabi_example_tests` | `example`, `multiprocess` | `MinimalExample`, `TutorialExample` |
| `mpcabi_vector_math_example_tests`, `mpcabi_heap_proxy_example_tests` | `rpc`, `heap`, `example`, `multiprocess` | `VectorMathExample`, `HeapProxyExample` |
| `mpcabi_c_facade_client_tests`, `mpcabi_c_facade_loader_tests` | `example`, `shared`, `multiprocess` | the C facade's server with its C client, and with its loader |
| `mpcabi_c_facade_python_tests`, `mpcabi_c_facade_python_exit_tests` | `example`, `shared`, `multiprocess`, `python` | the server with `facade.py`, with and without `facade_close()` |
| `mpcabi_shared_library_tests` | `rpc`, `shared`, `multiprocess` | `SharedLibrary`; only with `BUILD_SHARED_LIBS` |
| `mpcabi_doc_snippet_tests`, `mpcabi_doc_c_snippet_tests` | `docs` | the code of the pages, `Doc<Page>` suites in `tests/docs/` |
| `mpcabi_docs_check` | `docs` | `scripts/check_docs.py` |
| `mpcabi_config_mismatch_tests`, `mpcabi_config_consumer_tests` | `config` | a conflicting limit macro stops a build; a consumer gets the limits of the installed mpcabi |
| `mpcabi_package_version_tests` | `config` | the `find_package(mpcabi <version>)` requests that the package accepts; only with `MPCABI_INSTALL` |

The Python tests and `mpcabi_docs_check` need uv, the two `config` builds and `mpcabi_rpc_tslot_tests` a build that is
not cross-compiling. `scripts/ci/check-labels.sh <build>` fails when one of the labels above selects no test, or when
`heap` or `c-abi` leaves out `mpcabi_negative_tests`.

## Timeouts

`mpcabi_label_tests()` gives each test its labels and a TIMEOUT: 900 s with `config`, 180 s with `multiprocess`,
`example`, `shared`, `python` or `docs`, 120 s otherwise, and three times as long with `MPCABI_SANITIZE`. A test waits
for each process that it starts with a bound below its TIMEOUT, so it reports the hang and cleans up before CTest stops
it.

## Multiprocess harness

- A peer is an executable of its own, such as `mpcabi_multiprocess_peer`; CTest passes its path as an argument, which
  the test executable's `mpcabi::test::prepare()` reads.
- `tests/support/process.hpp`: `ChildProcess` starts a peer, optionally with its standard output in a file, waits for
  its exit with a timeout, and terminates, kills or, on POSIX, signals it.
- Names end with the steady clock modulo 10^9, some also with the process id and a counter, so that runs at once do not
  collide, and fit the 59 bytes of the `small-limits` preset. `transport_harness.hpp` has `uniqueEndpoint()`,
  `waitUntil()` and `ThreadGroup`, whose worker threads report failures instead of calling `EXPECT`.
- `shared_memory_cleanup.hpp` counts and removes the shared-memory objects of a name prefix that a killed peer left, on
  Linux.

## Skip codes

A test executable whose tests all need the fault backend calls `mpcabi::test::faultBackendGate()` in `prepare()`, which
returns 77, the test's `SKIP_RETURN_CODE`, when the backend cannot run here. A test elsewhere starts with
`skipWithoutFaultBackend("Suite.Name")`, which prints `SKIPPED Suite.Name: fault mapping backend unavailable`. With
`MPCABI_REQUIRE_FAULT_BACKEND=1`, as the `ci-*` test presets set, both fail instead
([fault mapping](../concepts/fault-mapping.md#requirements-and-limits)). CI runs the heap and multiprocess tests of the
userfaultfd legs again with `vm.unprivileged_userfaultfd=1` (`scripts/ci/uffd-rerun.sh`).

On Windows, `DocPermissions.GlobalNamespaceNeedsTheCreatePrivilege` and
`SharedHeapOptions.GlobalNamespaceIsUsedForEveryObject` take one of two branches: without SeCreateGlobalPrivilege
they check the error that names it, and with it, as in an elevated prompt, they use the Global namespace. Run them
both ways before a release.

## Small counts

A test uses the fewest threads, processes and iterations that show its behavior, and nothing repeats a test to catch a
race. A race gets a test that forces its order through a transport hook (`rpc/detail/test_hooks.hpp`, set with
`ScopedTestHook`) or a heap hook (`heap/detail/testing.hpp`), and waits for conditions with a deadline, as `waitUntil()`
does, rather than for a fixed time.

## Sanitizers

With `MPCABI_SANITIZE`, the Python tests are left out because an interpreter cannot load a facade built with a
sanitizer, and `mpcabi_heap_crash_tests` exits 77, since the sanitizer catches its peers' faults.
`tests/support/sanitizer.hpp` defines `MPCABI_TEST_SANITIZER_BUILD`, under which tests skip what a sanitizer runtime
changes, such as allocation counts ([tooling](tooling.md#sanitizers)).

## Adding a test

1. Add it to the executable of its layer as `TEST(Suite, WhatItShows)`; pages cite tests by that name
   ([test markers](tooling.md#documentation-checks)).
2. A new executable gets its labels and timeout from `mpcabi_add_library_test()`, or from `mpcabi_label_tests()` after
   `add_test()`; a new label goes into `scripts/ci/check-labels.sh`.
3. Start every peer at once: `connect()` waits for the server's listener, so no test sleeps for it.
4. Make it fail without the fix, then pass in Debug and Release, with both Linux fault backends.
