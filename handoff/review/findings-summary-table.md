# Review findings

## c-api (7)

| Sev | Finding | Where |
|---|---|---|
| critical | Peer-writable heap control block drives MAP_FIXED placement and unbounded segment indexing (reached from every C heap entry point) | `src/heap/shared_heap.cpp:888` |
| high | C heap handles never install the fault-mapping backend, so raw pointers into later segments crash or silently read zero pages | `src/heap/c_api.cpp:18` |
| medium | mpcabi_heap_free silently ignores pointers in segments this handle has not refreshed, and reports success | `src/heap/shared_heap.cpp:620` |
| medium | Heap C API never produces mpcabi_error_timeout or mpcabi_error_invalid_name, the codes documented for exactly these failures | `src/heap/c_api.cpp:46` |
| medium | mpcabi_heap_free can std::terminate on Windows: noexcept SharedHeap::free constructs a throwing mutex reference | `src/heap/shared_heap.cpp:618` |
| low | Caller argument errors surface as mpcabi_heap_status_os_error (window reserved before validation; heap-name limit ignores derived suffixes) | `src/heap/c_api.cpp:170` |
| low | C ABI contract test cannot detect C incompatibility and its opacity assertion is vacuous | `tests/test_c_abi_contract.cpp:74` |

Verification votes so far: confirmed 5, refuted 2

## examples (13)

| Sev | Finding | Where |
|---|---|---|
| critical | vector_math server dereferences and deletes raw VectorFile values supplied by clients without validation | `examples/vector_math/server.cpp:39` |
| high | Remote vector_math deadlocks if visit_ranges_until/find_first run on a thread other than the one that called initialize() | `examples/vector_math/vector_math_remote.cpp:153` |
| high | Example servers tear down state used by bound functions while their Rpc::Server session threads are still running | `examples/vector_math/server.cpp:155` |
| high | readme peer marks entry points noexcept but calls mpcabi APIs that throw, turning upstream or heap failures into std::terminate | `examples/readme/peer.cpp:131` |
| medium | ReadmeStackString adapter does not check the received size against the pushed bytes and relies on an undeclared NUL terminator | `examples/readme/ipc_traits.hpp:29` |
| medium | Remote vector_math does not match local behaviour on errors: exception types change and visitor exceptions are swallowed | `examples/vector_math/vector_math_remote.cpp:175` |
| low | Proxy's heap().contains() check rejects valid pointers in segments created after the proxy attached | `examples/readme/peer.cpp:126` |
| low | README minimal RPC snippet and examples/readme disagree on the shutdown signature | `README.md:61` |
| low | On Linux, demo servers leave stale shared-memory objects after Ctrl+C, so the README's fixed-name commands fail on restart | `examples/vector_math/server.cpp:131` |
| low | readme example heap geometry is rejected on 64 KiB-page Linux | `examples/readme/peer.cpp:20` |
| low | Remote facade keeps Rpc::Remote and callback guards in static storage, so exiting without shutdown() runs RPC teardown after thread_local state is destroyed | `examples/vector_math/vector_math_remote.cpp:33` |
| low | Setting MPCABI_BUILD_EXAMPLES=OFF while tests are enabled breaks CMake generation | `tests/CMakeLists.txt:130` |
| low | Vendored add_subdirectory always defines the global targets format, check-format and check-tidy | `CMakeLists.txt:176` |

## fault-mapping (14)

| Sev | Finding | Where |
|---|---|---|
| high | The userfaultfd guard skips segments it wrongly assumes are mapped, so accesses there silently read and write private zero pages | `src/heap/fault_mapping_registry.cpp:437` |
| high | userfaultfd: a later guard cannot re-register windows already owned by another guard (EBUSY), so a second heap in one process fails | `src/os/linux/fault_mapping_userfaultfd.cpp:265` |
| high | A concurrent first touch of a lazily mapped segment crashes the process: the losing thread gives up after a bounded spin with no yield | `src/heap/fault_mapping_registry.cpp:192` |
| high | The lazy resolver and SharedHeap::refreshMappings map the same segment independently; on Windows the second mapper always fails | `src/heap/fault_mapping_registry.cpp:393` |
| high | Windows VirtualAddressWindow::close only coalesces the placeholders; it never releases them | `src/os/windows/virtual_memory.cpp:72` |
| medium | registerFaultMappedHeap resets activeUsers, corrupting the reference count of in-flight readers (counter wrap leads to hang or use-after-free) | `src/heap/fault_mapping_registry.cpp:299` |
| medium | Faults inside an already-mapped segment are reported as resolved, turning a real SIGBUS or access violation into an endless re-fault loop | `src/os/posix/fault_mapping.cpp:60` |
| medium | The POSIX window close munmaps the whole range after segments left holes in it, destroying mappings that other threads placed there | `src/os/posix/virtual_memory_userfaultfd.cpp:29` |
| medium | userfaultfd is created without UFFD_USER_MODE_ONLY, so unprivileged processes get EPERM on default kernels and the default Linux backend is unavailable | `src/os/linux/fault_mapping_userfaultfd.cpp:39` |
| medium | The resolver trusts live, peer-writable control-block geometry and record.bytes for a MAP_FIXED mapping | `src/heap/fault_mapping_registry.cpp:392` |
| medium | The VEH and signal backends cannot resolve kernel-mode accesses: syscalls on lazily unmapped heap buffers fail | `src/os/windows/fault_mapping.cpp:18` |
| low | The signal hook is installed without SA_ONSTACK, so alt-stack handlers installed earlier never see stack overflows | `src/os/posix/fault_mapping.cpp:123` |
| low | The slot reference protocol is a store-buffering pattern but uses acq_rel instead of seq_cst | `src/heap/fault_mapping_registry.cpp:141` |
| low | The userfaultfd window is reserved as accounted private read-write memory (no MAP_NORESERVE) | `src/os/posix/virtual_memory_userfaultfd.cpp:15` |

## heap-core (4)

| Sev | Finding | Where |
|---|---|---|
| critical | refreshMappings/supportsRawPointers trust unvalidated segmentCount, causing OOB access on a corrupt or hostile control block | `src/heap/shared_heap.cpp:889` |
| high | Shared-heap payloads are under-aligned on Linux (DefaultAlignment=16 not honored) | `src/heap/shared_heap.cpp:959` |
| medium | free() reads a block header below the payload before validating the boundary (OOB read, breaks documented defensive no-op) | `src/heap/shared_heap.cpp:1039` |
| medium | findFreeBlock has no cycle/range guard; peer-corruptible free-list offsets cause OOB read or a lock-holding infinite loop | `src/heap/shared_heap.cpp:340` |

## os (11)

| Sev | Finding | Where |
|---|---|---|
| critical | POSIX fixed-address mapping uses MAP_FIXED without checking that the target lies inside the caller's reservation | `src/os/posix/shared_memory.cpp:157` |
| high | POSIX unmapping of fixed-address mappings leaves holes in the reserved window; the later window munmap can destroy unrelated mappings | `src/os/posix/shared_memory.cpp:204` |
| high | Windows VirtualAddressWindow::close() merges split placeholders but never releases them | `src/os/windows/virtual_memory.cpp:72` |
| high | Windows mapMapping() cannot map a range that is the tail of a larger placeholder, so out-of-order lazy faults fail | `src/os/windows/shared_memory.cpp:145` |
| high | The userfaultfd backend reserves the heap window as ordinary read-write private memory, so any unregistered or pre-populated part silently diverges from the shared heap | `src/os/posix/virtual_memory_userfaultfd.cpp:15` |
| medium | prepareSharedInitializationState() can overwrite a concurrent creator's state with Empty | `include/mpcabi/os/shared_initialization.hpp:88` |
| medium | On Windows, SharedMemory never removes the object name when the owner is destroyed, contrary to the createNew/createOrOpen contract | `src/os/windows/shared_memory.cpp:202` |
| medium | Base names are checked against the full 95-character OS limit and then get suffixes, so long endpoint and heap names fail later, as generic OS errors | `include/mpcabi/rpc/listener.hpp:112` |
| low | ManualResetEvent move assignment leaks the native event | `src/os/windows/event.cpp:46` |
| low | The signal backend's failure path builds strings and throws C++ exceptions inside the SIGSEGV handler | `src/os/posix/shared_memory.cpp:234` |
| low | POSIX create/open does not size the object atomically: a concurrent opener can see it before ftruncate and fail with 'size mismatch' | `src/os/posix/shared_memory.cpp:132` |

## production (32)

| Sev | Finding | Where |
|---|---|---|
| must | Default build fails to compile three test suites when GoogleTest is installed | `tests/CMakeLists.txt` |
| must | Vendored builds create global quality targets that collide with the parent project, plus other side effects | `CMakeLists.txt` |
| must | The userfaultfd CI job probably exercises none of the default Linux backend and still passes | `.github/workflows/ci.yml` |
| must | check-tidy cannot pass on any platform or generator | `cmake/CheckTidy.cmake` |
| should | check-format fails on 44 of 106 files and the clang-format version is not pinned | `cmake/CheckFormat.cmake` |
| should | CI does not run the format or tidy gates | `.github/workflows/ci.yml` |
| should | `cmake --preset coverage` fails at generate time because tests depend on example targets | `tests/CMakeLists.txt` |
| should | Labels of mpcabi_negative_tests are mangled, so `ctest -L heap` and `-L c-abi` skip them | `tests/CMakeLists.txt` |
| should | Unit test suites have no timeout outside CI, contrary to the documented deadlock policy | `tests/CMakeLists.txt` |
| should | -Werror and /WX are forced on everyone who builds the libraries, with no opt-out | `CMakeLists.txt` |
| should | SameMajorVersion package policy makes every 0.x release 'compatible' | `CMakeLists.txt` |
| should | CMakePresets.json needs CMake 3.25, works only with make, and has no Windows preset | `CMakePresets.json` |
| should | Unsupported platforms fail late in compilation, or are not rejected at all | `CMakeLists.txt` |
| should | Linking fails on glibc older than 2.34 because librt is never linked | `CMakeLists.txt` |
| should | MSVC flag branch breaks clang-cl and depends on CMake's implicit /EHsc | `CMakeLists.txt` |
| should | Windows package cannot hold Debug and Release, and Debug consumers get CRT mismatches | `CMakeLists.txt` |
| should | Installed-package consumer gate checks only include paths and runs only on Windows | `scripts/run-windows-full-tests.ps1` |
| should | Public headers fail to compile after <windows.h> without NOMINMAX | `include/mpcabi/rpc/stack.hpp` |
| should | Workflow hygiene: no permissions, concurrency or timeouts; floating runners and action tags | `.github/workflows/ci.yml` |
| should | CI matrix does not cover the configurations most likely to break | `.github/workflows/ci.yml` |
| should | No ThreadSanitizer preset or job, although concurrency is the library's main risk | `.github/workflows/ci.yml` |
| should | Version is duplicated in four places with no consistency check | `include/mpcabi/version.hpp` |
| should | No defined release process: no release workflow, no compatibility notes, no tag-to-version check | `CHANGELOG.md` |
| should | SECURITY.md gives no concrete reporting channel | `SECURITY.md` |
| should | No compiled getting-started path; the quick start fails on stock Linux and pitfalls are undocumented | `README.md` |
| nice | .clang-format-ignore matches nothing, and the format and tidy globs miss private headers | `.clang-format-ignore` |
| nice | Install copies README.md files into the public include tree | `CMakeLists.txt` |
| nice | No pkg-config file and no CPack or source packaging | `CMakeLists.txt` |
| nice | The advertised stable C headers are never compiled as C | `tests/CMakeLists.txt` |
| nice | BUILD_SHARED_LIBS=ON breaks Windows builds of the tests and examples | `examples/vector_math/CMakeLists.txt` |
| nice | Missing community and maintenance files | `.github/CODEOWNERS` |
| nice | .gitignore misses directories created by the project's own docs and CI | `.gitignore` |

## rpc-remote-server (13)

| Sev | Finding | Where |
|---|---|---|
| critical | Materialized callbacks are tied to the thread that registered them: passing one from another thread deadlocks the caller and the server session | `include/mpcabi/rpc/remote.hpp:335` |
| high | sendResponse is noexcept but SharedChannel::send throws on peer closure, so a disconnecting client std::terminate()s the whole server | `include/mpcabi/rpc/runtime.hpp:1093` |
| high | Accepted sessions whose client never attaches are never reaped (a worker thread and about 9 MiB leaked per connect) | `include/mpcabi/rpc/remote.hpp:829` |
| high | registerCallback holds callbackRegistrationsMutex_ across the blocking materialize RPC, which can deadlock with concurrent callback handlers | `include/mpcabi/rpc/remote.hpp:318` |
| high | RemoteCallbackGuard keeps a raw Remote*, so moving the Remote leaves guards dangling (use-after-free or leaked server stub slot) | `include/mpcabi/rpc/remote.hpp:183` |
| high | Lvalue-handler reuse is keyed only on the object's address, so a new handler at a reused address silently runs the old handler's copy | `include/mpcabi/rpc/remote.hpp:321` |
| high | Server accept loop busy-spins forever and run() never returns after Listener::requestStop(endpoint) | `include/mpcabi/rpc/remote.hpp:795` |
| medium | A failed get<T>() leaves the global trampoline rebound with an orphan token: existing pointers are misrouted and later used after free | `include/mpcabi/rpc/remote.hpp:96` |
| medium | getManual() callables keep a raw Runtime* that is never invalidated, so calls after close() or destruction are use-after-free | `include/mpcabi/rpc/manual_call.hpp:173` |
| medium | Server keeps references to caller-owned FunctionCollection/CallbackStubs, so temporaries dangle into every session | `include/mpcabi/rpc/remote.hpp:750` |
| medium | User callback handlers are destroyed while Runtime::callbacksMutex_ is held; a handler that owns a guard re-locks it and runs an RPC (self-deadlock on Linux) | `include/mpcabi/rpc/remote.hpp:536` |
| low | Session closure depends on Runtime destruction, so runtime()/runtimeHandle() keep stopped sessions' channels open and clients hang | `include/mpcabi/rpc/remote.hpp:742` |
| low | TypeRegistry is modified by registerCallback without a lock while other threads read it | `include/mpcabi/rpc/remote.hpp:314` |

## rpc-runtime (11)

| Sev | Finding | Where |
|---|---|---|
| critical | Materialized callbacks are routed to the registering thread; using one from a call on any other client thread deadlocks the session | `include/mpcabi/rpc/runtime.hpp:331` |
| high | Full pending buffer drops an already-dequeued message: its owner hangs forever and orphaned replies fill the buffer for good | `include/mpcabi/rpc/runtime.hpp:1237` |
| high | `sendResponse` is noexcept but `SharedChannel::send` throws once the peer has closed: a client that disconnects mid-call terminates the server process | `include/mpcabi/rpc/runtime.hpp:1093` |
| high | A `Remote` destroyed after its thread's thread-local teardown (e.g. static storage) uses the already-destroyed `thread_local` `threadStates_` vector | `include/mpcabi/rpc/runtime.hpp:97` |
| medium | Final Return can be lost: the empty-queue check and the peer-closed check in `waitForReturn` are not atomic | `include/mpcabi/rpc/runtime.hpp:979` |
| medium | Peer-supplied `errorText` is used as a C string without checking for a NUL terminator (out-of-bounds read) | `include/mpcabi/rpc/runtime.hpp:380` |
| medium | Peer-controlled parent links can form a cycle; `isDescendantOrDirectChild` then spins forever while holding the runtime mutexes | `include/mpcabi/rpc/runtime.hpp:1310` |
| medium | Callback handlers are destroyed while `callbacksMutex_` is held; a handler whose destructor uses the same `Runtime` self-deadlocks on Linux | `include/mpcabi/rpc/runtime.hpp:239` |
| medium | Callback stub pointers alias across server sessions; a stored pointer runs whichever session is currently dispatching | `include/mpcabi/rpc/runtime.hpp:1565` |
| low | About 259 KiB and 193 KiB temporaries on the native stack in `threadState()` and `requestStop()` | `include/mpcabi/rpc/runtime.hpp:693` |
| low | Parent records leak on throwing paths, contrary to the documented frame-record invariant | `include/mpcabi/rpc/runtime.hpp:352` |

## rpc-serialization (14)

| Sev | Finding | Where |
|---|---|---|
| critical | Callbacks are routed to the thread that registered them, so using a registered callback from any other client thread deadlocks | `include/mpcabi/rpc/runtime.hpp:331` |
| high | ManualCall::push(value) / CallWriter::push(value) put the value in the sequential argument area and shift every wire argument | `include/mpcabi/rpc/stack.hpp:247` |
| high | resolveNullTerminated returns the raw peer-supplied pointer when no copy is attached, and the documented callback pattern dereferences it | `include/mpcabi/rpc/callback.hpp:124` |
| high | Callback stubs strlen and copy every char* argument, over-reading binary or output buffers and failing on large shared-heap strings | `include/mpcabi/rpc/runtime.hpp:1363` |
| high | Stub pointers are process-global, but slot bindings are per session and chosen through thread-local Runtime::current(), so a stored callback can reach the wrong client | `include/mpcabi/rpc/runtime.hpp:1560` |
| medium | No helper checks NUL termination of peer-supplied strings; with StackBytes == MaxStackBytes, string scans run past the 64 KiB heap block | `include/mpcabi/rpc/callback.hpp:154` |
| medium | Callback invocations ignore copy-back records, so output buffers in callback arguments are silently lost | `include/mpcabi/rpc/runtime.hpp:341` |
| medium | ManualRemoteFunction keeps a raw Runtime* that is never unbound, so a call after Remote::close() is a use-after-free | `include/mpcabi/rpc/manual_call.hpp:186` |
| medium | Stub registration assumes registry slot index == CallbackStub TSlot; duplicate or combined stub sets silently invoke the wrong callback | `include/mpcabi/rpc/callback.hpp:331` |
| medium | Value deserialization bit-casts untrusted peer bytes into bool and enum types, which is UB for invalid representations | `include/mpcabi/rpc/stack.hpp:310` |
| medium | Address-based callback reuse merges distinct handler objects that occupy the same address | `include/mpcabi/rpc/remote.hpp:321` |
| medium | Remote::registerCallback mutates the shared TypeRegistry without synchronization | `include/mpcabi/rpc/traits.hpp:367` |
| low | pointerInfo() reports null and unknown peer pointers as readable/writable in this process | `include/mpcabi/rpc/callback.hpp:94` |
| low | CallWriter copy-back records are never cleared, so a ManualCall invoked twice re-applies stale copy-backs | `include/mpcabi/rpc/manual_call.hpp:129` |

Verification votes so far: confirmed 7, refuted 3

## tests (11)

| Sev | Finding | Where |
|---|---|---|
| critical | Peer-writable ring indices head/tail are used as array indexes without bounds checks; malformed-input tests only cover callbackPointerCopyCount | `include/mpcabi/rpc/channel.hpp:409` |
| medium | On the default Linux userfaultfd backend most raw-pointer heap tests silently return and are reported PASSED | `tests/test_heap.cpp:38` |
| medium | Where userfaultfd is permitted, three tests fail every time because they assume signal/VEH guard semantics | `tests/test_heap.cpp:132` |
| medium | Integration test mains call shim-only testing::RunAllTests(); the default build breaks when a real GoogleTest is installed | `tests/test_multiprocess.cpp:309` |
| medium | SharedChannel::close notifies without the queue mutex (lost wake-up), and the closure wake-up tests cannot detect it | `include/mpcabi/rpc/channel.hpp:180` |
| medium | waitForReturn can drop a final Return queued just before peer close; no test covers draining after close | `include/mpcabi/rpc/runtime.hpp:977` |
| medium | Server readiness is a fixed 200 ms sleep, and clients do not retry opening the listener | `tests/test_multiprocess.cpp:100` |
| low | Negative and unclean-exit tests accept any non-zero exit code, so they pass without exercising their scenario | `tests/test_multiprocess.cpp:86` |
| low | Wall-clock-dependent assertions, and a shim assertion failure with live threads aborts the whole binary | `tests/test_thread.cpp:166` |
| low | Thread tests use fixed names that become shared Windows kernel objects across concurrent test runs | `tests/test_thread.cpp:27` |
| low | Killed peers leave POSIX shared-memory objects behind, and harness cleanup cannot run before the CTest timeout | `tests/support/process_posix.cpp:147` |

## thread (7)

| Sev | Finding | Where |
|---|---|---|
| high | POSIX: a client killed while waiting on the listener's shared condvar can permanently wedge the server's accept broadcasts (glibc 2.25-2.40) | `src/thread/posix/shared_sync.cpp:240` |
| high | Windows: SharedPriorityMutexRef::lock() silently accepts WAIT_ABANDONED, so peers continue on half-updated shared state | `src/thread/windows/shared_sync.cpp:130` |
| medium | POSIX timed waits silently use CLOCK_REALTIME: _POSIX_CLOCK_SELECTION is tested without including <unistd.h> | `src/thread/posix/shared_sync.cpp:26` |
| medium | SharedChannel::close() publishes closure and broadcasts without holding the queue mutex, so a waiter can miss it and sleep forever | `include/mpcabi/rpc/channel.hpp:180` |
| medium | Windows condition-variable emulation: notifyAll does not wake all current waiters, so an accepted client can stall until its handshake deadline | `src/thread/windows/shared_sync.cpp:183` |
| medium | POSIX shared and local mutexes hard-require PI futexes: initialization fails without kernel PI support, and contended locks across PID namespaces block forever | `src/thread/posix/shared_sync.cpp:92` |
| low | initializeSharedEvent is not idempotent: a late caller resets `signaled` with a plain store outside the event mutex | `src/thread/posix/shared_sync.cpp:159` |
