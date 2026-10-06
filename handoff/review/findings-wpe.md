## [unverified] [critical] vector_math server dereferences and deletes raw VectorFile values supplied by clients without validation
examples/vector_math/server.cpp:39 (scope examples)

VectorFile crosses the wire as a raw server heap address: vector_math_rpc_traits.hpp:16-20 uses TransferKind::Handle, which copies the pointer bits. Every *_wire function passes the client-supplied value straight to the engine. check_file only rejects nullptr (vector_math_engine.cpp:37-43), close_vector does 'delete file' (vector_math_engine.cpp:193-196), and get_at, write_at and compare_ranges dereference it (vector_math_engine.cpp:204-252, 326-345). There is no table of live handles and no per-session ownership, so the server cannot detect stale, closed or foreign handles. SECURITY.md:19-20 says raw pointer values are not validated by crossing the RPC boundary and that peer-originated data must be checked before use. The README presents this example as the opaque-handle pattern, yet it does neither. Because one server process serves every client, a single faulty client can corrupt the process all clients depend on.

Failure scenario: A client calls vector_math::close_vector(alpha) twice, or calls get_at(alpha, 0) after close_vector(alpha). The server session thread then performs a double delete or a use-after-free: glibc aborts with 'double free detected', or the heap is silently corrupted. Every other connected client loses the server. Their in-flight calls then block forever, because an aborted server never publishes serverClosed. Any invalid handle value sent by a misbehaving peer is dereferenced in the same way.

Suggested fix: Keep open files in a server-side table and hand out opaque ids, or validate each incoming pointer against a set of live handles. Scope handles to the session that opened them, reject unknown or closed handles with an error, and close a session's remaining handles when it disconnects.

## [unverified] [high] Remote vector_math deadlocks if visit_ranges_until/find_first run on a thread other than the one that called initialize()
examples/vector_math/vector_math_remote.cpp:153 (scope examples)

register_callbacks() materializes the OnRange/Predicate pairs once, during initialize(). The server binds each materialized slot to the client thread that registered it. __mpcabi_materialize_callback stores ownerThreadId = activeRequestSourceThreadId (include/mpcabi/rpc/runtime.hpp:1143-1147). importCallback reuses that binding when the descriptor later arrives as an argument (runtime.hpp:284-295). invokeRemoteCallback then sets destinationThreadId = binding.ownerThreadId (runtime.hpp:331). On the client, canDispatchWhileWaiting refuses a CallbackCall addressed to another thread (runtime.hpp:467-471). Remote has no background dispatcher, so the message stays parked forever. Local mode has no thread restriction, which contradicts the README claims 'Same public API, local or remote' and 'the public API is identical after initialization'. docs/callbacks.md says nothing about this thread affinity.

Failure scenario: Call vector_math::initialize(config) on the main thread, then call vector_math::find_first(file, &is_value_203) from a std::thread. The server's Predicate stub sends a CallbackCall addressed to the main thread's logical id and waits. The worker thread receives it, parks it, and keeps waiting for find_first. Both the worker and that server session hang permanently. Later calls from the main thread on the same Remote also hang, because the waiting server parks requests from other conversations. The same client code linked against vector_math_local works.

Suggested fix: Register the callback pair on the calling thread for each visit_ranges_until/find_first call, as in the per-call guard pattern of docs/remote-c-abi.md. Alternatively, record the initializing thread and throw on calls from any other thread. Document the thread affinity of materialized callbacks in docs/callbacks.md.

## [unverified] [high] Example servers tear down state used by bound functions while their Rpc::Server session threads are still running
examples/vector_math/server.cpp:155 (scope examples)

Server::requestStop() (include/mpcabi/rpc/remote.hpp:723-727) only sets a flag and wakes the listener. Session threads keep dispatching until the accept thread or ~Server stops and joins them (remote.hpp:706-711, 787-803), and ~Server runs only when 'server' leaves scope after the return statement. server.cpp calls vector_math::engine::shutdown() before that. That call switches the non-atomic gAllocationMode to Local and nulls gServerHeap while sessions may be inside load_range, free_range or visit_ranges_until. From then on, release_range calls delete[] on shared-heap blocks (vector_math_engine.cpp:115-130), and allocate_range returns new[] memory that is valid only in the server process. examples/readme/peer.cpp repeats the pattern. runOwnerServer calls gOwnerHeap.reset() at line 194, destroying the ServerHeap while owner_allocate_text/owner_free_text can still run, and the unique_ptr is checked then used without synchronization. runProxyServer nulls gOwnerAllocateText, gOwnerFreeText and gOwnerShutdown and resets gProxyHeap (lines 214-217) while foo_impl may sit between its null checks (line 121) and its calls (lines 131-139). Destroying the heap there also breaks the docs/fault-backends.md rule that a heap must not be destroyed while another thread may fault inside its window.

Failure scenario: Client A is in a remote visit_ranges_until, so its server session is inside engine::visit_ranges_until waiting on A's callback. Client B then calls request_server_shutdown(). Within 10 ms the server main thread runs engine::shutdown(). A's next RangeGuard calls delete[] on a ServerHeap block (glibc aborts with 'free(): invalid pointer', or MSVC reports heap corruption). The next chunk sent to A is a server-local new[] pointer, which A dereferences. In the readme proxy, client B's shutdown_proxy clears gOwnerFreeText and unmaps gProxyHeap while client A's foo is waiting on its printLine callback. foo_impl then reads unmapped heap memory and calls a null function pointer.

Suggested fix: Destroy the Rpc::Server before releasing anything its handlers use: put '{ Rpc::Server server{...}; wait_until_stopped(server); }' first, then call engine::shutdown(), gOwnerHeap.reset() or clear the proxy globals. Keep globals that handlers read immutable (or atomic) for the server's whole lifetime.

## [unverified] [high] readme peer marks entry points noexcept but calls mpcabi APIs that throw, turning upstream or heap failures into std::terminate
examples/readme/peer.cpp:131 (scope examples)

foo_impl and proxy_shutdown are noexcept but call the trampolines returned by Remote::get. RemoteFunctionPointerSlot::invoke (include/mpcabi/rpc/remote.hpp:117-144) is not noexcept: it throws RpcError when unbound, passes on TransportError from SharedChannel::send and waitForReturn (channel.hpp:94-97, runtime.hpp:979-982), and throws RpcError for Failure responses (runtime.hpp:376-381). owner_allocate_text is noexcept, but copyToHeap calls ServerHeap::malloc, which throws HeapError('shared heap exhausted') instead of returning nullptr (src/heap/shared_heap.cpp:583-592). So the nullptr check at peer.cpp:42 never handles exhaustion. The string-client callback lambda (peer.cpp:241-244) is also noexcept, but CallbackCall::resolveNullTerminated throws CallbackError when an attached copy fails validation (callback.hpp:133-141). In each case the exception reaches a noexcept boundary and the process terminates instead of returning an error code. That defeats the isolation and supervision use case the README advertises.

Failure scenario: Start owner-server and proxy-server, then stop the owner gracefully, for example by having any client of the owner endpoint call owner_shutdown. Run string-client. In the proxy, foo_impl calls gOwnerAllocateText and SharedChannel::send throws TransportError('cannot send on a closed shared channel'). The exception leaves the noexcept function, so std::terminate aborts the proxy. The client then blocks forever in waitForReturn, because the aborted proxy never sets serverClosed. Separately, allocate ~8 KB texts through owner_allocate_text without freeing them: once the 4 x 16 KiB heap is full, malloc throws inside the noexcept function and the owner server aborts.

Suggested fix: Remove noexcept from these bound functions (the dispatcher already turns exceptions into Failure responses), or wrap their bodies in try/catch and return error codes. Use tryResolveNullTerminated in the callback lambda. Catch mpcabi::heap::HeapError around malloc instead of relying on a nullptr return.

## [unverified] [medium] ReadmeStackString adapter does not check the received size against the pushed bytes and relies on an undeclared NUL terminator
examples/readme/ipc_traits.hpp:29 (scope examples)

readArgument validates only the RemoteStackAddress: reader.pointer checks that text.count() bytes are in range. It then returns {pointer, size}, where size is read separately from the wire. size is never compared with text.count(), and data[size] is never checked for a terminator. Consumers trust both. owner_allocate_text/copyToHeap copies size bytes (peer.cpp:39-47), and foo_impl's checksum(stackText.data) scans for a NUL (peer.cpp:138). This contradicts SECURITY.md:19, which says counts and offsets must be treated as untrusted and range-checked before use. On the sending side, writeArgument pushes value.size + 1 bytes. A {data, size} string that is not NUL-terminated is therefore over-read by one byte, and size == SIZE_MAX wraps to a zero-byte push.

Failure scenario: A peer sends owner_allocate_text with a size larger than the number of bytes it pushed, and memcpy reads past the validated stack range. With the default 8 KiB session stack, the over-read stays inside the 64 KiB SharedStack storage. With a server configured for StackBytes{65536}, the text sits at the end of that storage, so the read runs past the heap allocation and the extra bytes are copied into the shared heap. A size above the 16 KiB segment size makes malloc throw inside the noexcept function, and the owner aborts.

Suggested fix: In readArgument, require text.count() >= 1, size == text.count() - 1 and pointer[size] == 0, and throw StackError otherwise. In writeArgument, push exactly value.size bytes plus an explicit terminator, and reject size == SIZE_MAX.

## [unverified] [medium] Remote vector_math does not match local behaviour on errors: exception types change and visitor exceptions are swallowed
examples/vector_math/vector_math_remote.cpp:175 (scope examples)

README.md:197 claims 'the public API is identical after initialization'. In local mode the engine throws std::out_of_range or std::invalid_argument (vector_math_engine.cpp:37-52, 272-275). In remote mode the server dispatcher turns those exceptions into Failure text (runtime.hpp:1012-1021), and the client rethrows them as mpcabi::RpcError, a std::runtime_error (runtime.hpp:376-381). A visitor exception also propagates in local mode, and tests/test_vector_math_example.cpp:172-189 relies on that. In remote mode the OnRange adapter catches it and returns 0 (vector_math_remote.cpp:175-178), so visit_ranges_until stops and returns a partial count with no error.

Failure scenario: In mpcabi_vector_math_local_example, 'try { vector_math::get_at(alpha, 99); } catch (const std::out_of_range&) {...}' handles the error. In the remote client, mpcabi::RpcError escapes the same code. A registered OnRange that throws makes the local visit_ranges_until throw, while the remote one silently returns 5 instead of 16.

Suggested fix: Either document the differences, or send an error category with the failure (or return status codes from the wire functions) and rethrow the matching exception on the client. Record a visitor failure in the adapter and rethrow it after the remote call returns.

## [unverified] [low] Proxy's heap().contains() check rejects valid pointers in segments created after the proxy attached
examples/readme/peer.cpp:126 (scope examples)

foo_impl rejects shared_text unless gProxyHeap->heap().contains(sharedText) is true. SharedHeap::contains only looks at the process-local segments_ table (src/heap/shared_heap.cpp:688-702, 1126-1136). An opener fills that table when it opens the heap and inside malloc: refreshMappings is called only at shared_heap.cpp:488, 577 and 585. Segments the owner adds later are mapped lazily by the fault handler and never added to segments_. The proxy never mallocs, so its table stays frozen at startup.

Failure scenario: After the proxy has started, the owner heap grows a second 16 KiB segment, for example because segment 0 is full of outstanding owner_allocate_text blocks. A string-client started afterwards gets heapText from segment 1. That pointer is valid and readable in the proxy, yet foo_impl returns -2 and the client reports failure.

Suggested fix: Validate against the fixed reserved window (fixedBaseAddress() to fixedBaseAddress() + reservedBytes()) and the control block's active segment records, or make contains() consult the control block instead of the local segments_ table.

## [unverified] [low] README minimal RPC snippet and examples/readme disagree on the shutdown signature
README.md:61 (scope examples)

README.md:189 says examples/readme 'mirrors the README-level API', but the two use different shutdown signatures. The README server binds 'void shutdown() noexcept' and its client uses 'using Shutdown = void (*)(void);' (README.md:61-64, 88). The example binds 'int trivial_shutdown()' and its client uses 'typedef int (*ReadmeShutdown)(void);' (examples/readme/common.h:21, peer.cpp:87-91 and 177-179). mpcabi matches functions by name only, so the mismatch shows up only when the return value is decoded.

Failure scenario: Run the README server snippet, then 'mpcabi_readme_peer_example trivial-client demo.endpoint'. The server performs the shutdown and exits. The client's decodeReturnValue<int> then reads 4 bytes from an empty return stack and throws StackError('stack access outside used extents'), so the client exits with EXIT_FAILURE even though the shutdown succeeded.

Suggested fix: Use one signature in both places, for example 'int shutdown(void)' returning 0. State in the README that client and server signatures must match, because only the name is checked.

## [unverified] [low] On Linux, demo servers leave stale shared-memory objects after Ctrl+C, so the README's fixed-name commands fail on restart
examples/vector_math/server.cpp:131 (scope examples)

The vector_math server, the readme peer servers and the README server snippet exit cleanly only through a client shutdown RPC, and none of them handle SIGINT or SIGTERM. On POSIX, objects are created with shm_open(O_CREAT | O_EXCL) (src/os/posix/shared_memory.cpp:71-76) and unlinked only by destructors. README.md:207-215 tells users to run with the fixed names demo.endpoint and demo.heap.

Failure scenario: Start 'mpcabi_vector_math_remote_server demo.endpoint demo.heap'. The client fails (for example through the documented fixed-address mapping failure) or is never started, so the user presses Ctrl+C. Rerunning the same command then fails with 'shm_open create: File exists' until the /dev/shm/demo.* objects are deleted by hand.

Suggested fix: Install a SIGINT/SIGTERM handler that only sets the stop flag, so the normal destructors run. Document the manual cleanup, or use unique names in the README commands.

## [unverified] [low] readme example heap geometry is rejected on 64 KiB-page Linux
examples/readme/peer.cpp:20 (scope examples)

HeapSegmentBytes is 16384 here, and docs/shared-heap.md:10 shows the same 65536/16384 geometry. SharedHeap::validateCreateParameters requires the reserved and segment sizes to be multiples of sysconf(_SC_PAGESIZE) (src/heap/shared_heap.cpp:778-783).

Failure scenario: On an aarch64 kernel with 64 KiB pages, such as a kernel-64k build, owner-server throws 'shared heap sizes must be multiples of the host page size', so the README string/heap/callback scenario cannot run. vector_math uses 64 KiB segments and is unaffected.

Suggested fix: Derive the segment size from the page size at runtime, for example max(16 KiB, page size), or use 64 KiB segments in both the example and the docs.

## [unverified] [low] Remote facade keeps Rpc::Remote and callback guards in static storage, so exiting without shutdown() runs RPC teardown after thread_local state is destroyed
examples/vector_math/vector_math_remote.cpp:33 (scope examples)

gRemote, gOnRangeGuard and gPredicateGuard are namespace-scope statics. If the program exits without calling vector_math::shutdown(), for example by returning from main or calling std::exit, their destructors run during static destruction. The guards send __mpcabi_release_callback RPCs, and destroying the Remote destroys its Runtime, whose destructor calls releaseCurrentThreadState() (runtime.hpp:94-98, 720-738). Both paths use the thread_local Runtime::threadStates_ vector. The main thread's thread_local objects are destroyed before any static destructor runs (C++ basic.start.term; glibc runs TLS destructors before atexit handlers). So these paths walk, and may append to, a destroyed std::vector. Local mode needs no shutdown at all, and vector_math.hpp:40-41 does not say shutdown() is required.

Failure scenario: On Linux with libstdc++, initialize the remote facade, make one call, and return from main without vector_math::shutdown(). At exit, the guard destructor calls Runtime::threadState(), which iterates the freed buffer of the destroyed thread_local vector and may push_back into it. The process can corrupt its heap or crash during exit. If the server is already gone, the release RPC can also block exit indefinitely.

Suggested fix: Document shutdown() as mandatory, or have initialize() register it with std::atexit. Better still, keep the facade state in an object that is torn down explicitly, and never issue RPCs from static destructors.

## [unverified] [low] Setting MPCABI_BUILD_EXAMPLES=OFF while tests are enabled breaks CMake generation
tests/CMakeLists.txt:130 (scope examples)

tests/CMakeLists.txt links mpcabi_vector_math_remote_client and mpcabi_vector_math_engine, and uses $<TARGET_FILE:...> on the three vector_math executables (lines 117-132). Those targets exist only when MPCABI_BUILD_EXAMPLES is ON (CMakeLists.txt:221-224), yet README.md documents the two options as independent.

Failure scenario: A top-level 'cmake -S . -B build -DMPCABI_BUILD_EXAMPLES=OFF' leaves tests ON by default. Generation then fails with 'Error evaluating generator expression $<TARGET_FILE:mpcabi_vector_math_local_example> ... No target'.

Suggested fix: Guard the example-backed tests with if(MPCABI_BUILD_EXAMPLES) or if(TARGET ...), or force examples on whenever tests are enabled.

## [unverified] [low] Vendored add_subdirectory always defines the global targets format, check-format and check-tidy
CMakeLists.txt:176 (scope examples)

README.md:139-149 says that under add_subdirectory only tests, examples and install rules are switched off. The root CMakeLists.txt still always creates check-format and check-tidy, and creates format whenever clang-format is found (CMakeLists.txt:168-185 and 207-219). CMake target names are global (CMP0002).

Failure scenario: A parent project that already has a format or check-format target adds mpcabi using the README 'Vendored copy' snippet. Configure fails with 'add_custom_target cannot create target check-format because another target with the same name already exists'.

Suggested fix: Create these quality targets only when mpcabi is the top-level project, or give them an mpcabi- prefix (mpcabi-format, mpcabi-check-format, mpcabi-check-tidy).

## [unverified] [critical] Peer-writable ring indices head/tail are used as array indexes without bounds checks; malformed-input tests only cover callbackPointerCopyCount
include/mpcabi/rpc/channel.hpp:409 (scope tests)

SECURITY.md says counts and offsets from the peer are untrusted and must be range-checked. `WireQueue::head`, `tail` and `count` (wire.hpp) are plain uint32 fields inside the shared ChannelState, which both processes map read-write. `pushLocked` runs `queue.messages[queue.tail] = message` (channel.hpp:409) and `popLocked` runs `message = queue.messages[queue.head]` (channel.hpp:417) with no check against `queueCapacity_` or `MaxQueueMessageCount`. The modulo in `nextIndex` is only applied after the access. The test suite's malformed-wire coverage is a single test, `Rpc.RejectsMalformedCallbackPointerCopyCount` (tests/test_rpc.cpp:893-938), which covers only callbackPointerCopyCount. No test corrupts the queue indices or count, the message string fields, or callback string copies, even though `RejectsChannelProtocolVersionMismatch` (tests/test_rpc.cpp:833-841) shows how to do it through a second mapping. Two other peer-controlled fields have the same gap. First, a Failure response's errorText becomes `RpcError{response.errorText.data()}` (include/mpcabi/rpc/runtime.hpp:380), which strlen()s past the 128-byte array, the last member of a heap-allocated WireMessage, when the peer omits the NUL. Second, `tryResolveNullTerminated` and `copyNullTerminatedFromRemote` (include/mpcabi/rpc/callback.hpp:110-160) return a copied buffer without checking that a terminator exists within byteCount.

Failure scenario: A connected client already has `<endpoint>.session.N` mapped read-write. It stores `state->serverToClient.tail = 16` (MaxQueueMessageCount) and then calls any function. The server's `sendResponse` calls `pushLocked`, which writes one WireMessage (about 3 x 64 KiB) at `messages[16]`. Because serverToClient is the last member of ChannelState, that write lands past the end of the session mapping, in whatever the server has mapped next: memory corruption or SIGSEGV. A larger tail value picks an arbitrary offset. In the README's sandboxing use case, a compromised server can do the same to the host client through `clientToServer.tail`. Setting head >= 16 gives an out-of-bounds read of a forged message.

Suggested fix: Under the queue mutex, validate head < queueCapacity_, tail < queueCapacity_ and count <= queueCapacity_ in send, receive, trySend and tryReceive. Treat a violation as TransportError and mark the channel broken. Build exception text with strnlen bounded to errorText.size(). Reject null-terminated copies that have no NUL within byteCount. Add negative tests that corrupt these fields through a second SharedMemory::openExisting mapping.

## [unverified] [medium] On the default Linux userfaultfd backend most raw-pointer heap tests silently return and are reported PASSED
tests/test_heap.cpp:38 (scope tests)

18 of the 29 tests in test_heap.cpp return early when `faultMappingBackendAvailable()` is false (test_heap.cpp:38-41). So do `MultiprocessSharedHeap.ExchangesRawPointersAllocatedByBothProcesses` (test_multiprocess.cpp:264-267), `ReadmeExamples.StringHeapStackCallbackProxyRunEndToEnd` (test_readme_example.cpp:96-99) and both remote VectorMath tests (test_vector_math_example.cpp:134, 199). The two fault tests accept the 77 sentinel. The shim has no skip state, so all of these are counted as passed. The default Linux backend calls `userfaultfd()` without UFFD_USER_MODE_ONLY (`UserModeOnlyFlag = 0`, src/os/linux/fault_mapping_userfaultfd.cpp:39, 55). The kernel returns EPERM for a caller without CAP_SYS_PTRACE unless vm.unprivileged_userfaultfd=1. Upstream defaults it to 0 since Linux 5.11, mainstream distros set 0, and Docker's default seccomp profile blocks the syscall. So a normal unprivileged build with the default backend never runs the allocator, coalescing, invariant, double-free, ownership or raw-pointer tests, and the CI `linux-userfaultfd-build` job stays green anyway. Many of the skipped tests (allocation, coalescing, invariants) do not need fault mapping at all. They are skipped only because they go through ServerHeap, which requires an installed guard.

Failure scenario: Break free-list coalescing in the TLSF allocator. Configure with the README's Linux command (default userfaultfd backend) and run ctest as a normal user or inside Docker. mpcabi_heap_tests still passes because every allocator test returned before doing anything.

Suggested fix: Add visible skip support to the shim, for example a SKIPPED count, or map skips to a CTest SKIP_RETURN_CODE. Fail CI when the configured default backend is unavailable, or run that job with a host setting that allows it. Pass UFFD_USER_MODE_ONLY. Move backend-independent allocator tests onto `SharedHeap::createNewAt` with `VirtualAddressWindow::reserve`, as the C API tests already do, so they do not depend on the guard.

## [unverified] [medium] Where userfaultfd is permitted, three tests fail every time because they assume signal/VEH guard semantics
tests/test_heap.cpp:132 (scope tests)

Under the userfaultfd backend, a FaultMappingGuard takes a snapshot of the heap windows registered at construction and registers only each window's not-yet-committed suffix with its own userfaultfd (src/os/linux/fault_mapping_userfaultfd.cpp:94-136, 248-289). Three tests break on that. (a) `SharedHeap.InstallsFaultMappingGuardWhenBackendIsAvailable` (test_heap.cpp:126-134) builds a guard with no heap registered. The snapshot count is 0, so `createUserFaultState` returns nullptr (lines 258-262), `installed()` is false, and the test fails. (b) In `SharedHeap.MultipleFaultMappingGuardsRemainIndependentlyInstalled` (test_heap.cpp:146-165), ServerHeap's own guard (src/heap/shared_heap.cpp:1154) has already registered [base+8192, base+32768). The `first` guard's UFFDIO_REGISTER of the same range fails with EBUSY, because a VMA can belong to only one userfaultfd. `registerWindow` returns Failed, `first.installed()` is false, and the test fails. (c) In `MultiprocessFaultMapping.MapsCommittedHeapSegmentOnFault`, the fault client registers the heap while segmentCount==1, so its guard covers only [base+16384, base+65536). The value lives in committed segment 0 inside a PROT_READ|PROT_WRITE anonymous reservation (src/os/posix/virtual_memory_userfaultfd.cpp:15-22). The read never faults and returns 0 from the zero page, and the client exits 1 with 'fault mapped value mismatch' (multiprocess_peer.cpp:645-649). So the lazy-mapping flow described in docs/testing.md does not work on the default Linux backend. These failures are hidden by the silent skip on unprivileged hosts and by every other Linux CI job using the signal backend.

Failure scenario: Run mpcabi_heap_tests and mpcabi_multiprocess_tests from a userfaultfd build as root, or with vm.unprivileged_userfaultfd=1. The three tests above fail on every run.

Suggested fix: Define the per-backend contract. Either make the userfaultfd backend process-global, with one userfaultfd shared by all guards that also covers committed-but-unmapped segments, or adjust or gate these tests on `configuredFaultMappingBackend()`. Add a CI job that runs the userfaultfd backend with permission.

## [unverified] [medium] Integration test mains call shim-only testing::RunAllTests(); the default build breaks when a real GoogleTest is installed
tests/test_multiprocess.cpp:309 (scope tests)

MPCABI_FORCE_GTEST_SHIM defaults to OFF in the root CMakeLists.txt. tests/CMakeLists.txt:10-22 then uses `find_package(GTest)` when it can, and links mpcabi_gtest_no_main to GTest::gtest. test_multiprocess.cpp:309, test_readme_example.cpp:119 and test_vector_math_example.cpp:221 call `testing::RunAllTests()`, which exists only in the shim (tests/gtest_shim/gtest/gtest.h:44). Real GoogleTest provides InitGoogleTest() and RUN_ALL_TESTS() instead. So the default configuration does not compile on any host that has GTest (libgtest-dev, vcpkg, conda). The backend-matrix commands in docs/testing.md omit -DMPCABI_FORCE_GTEST_SHIM=ON and would hit this. CI always forces the shim, so the real-GTest path is never built.

Failure scenario: `apt install libgtest-dev && cmake -S . -B build -DMPCABI_BUILD_TESTS=ON && cmake --build build` fails in three targets with "'RunAllTests' is not a member of 'testing'" (MSVC: C2039).

Suggested fix: In these mains, call `::testing::InitGoogleTest(&argc, argv)` and then `return RUN_ALL_TESTS();`, after argument handling. Add InitGoogleTest and RUN_ALL_TESTS to the shim, or always link the shim for these targets. Add one CI job that builds against real GTest.

## [unverified] [medium] SharedChannel::close notifies without the queue mutex (lost wake-up), and the closure wake-up tests cannot detect it
include/mpcabi/rpc/channel.hpp:180 (scope tests)

`close()` stores the closed flag and calls notifyAll on notEmpty and notFull without taking the queue mutex (channel.hpp:174-183, 355-367). `receive()` and `send()` check `isEmpty/isFull && !closed` under the mutex and then call an untimed `wait()` (channel.hpp:90-93, 114-117). A close can land between a waiter's predicate check and its registration as a waiter. On POSIX that means before pthread_cond_wait has queued the waiter. On Windows it means before `waiters.fetch_add` (src/thread/windows/shared_sync.cpp:182), so `notifyAll` sees waiters==0 and releases nothing (lines 228-241). In either case the wake-up is lost and the waiter sleeps forever. That breaks the docs/synchronization.md 'Close' guarantee. `RpcTransport.BlockedReceiveWakesWhenPeerCloses` and `BlockedProducerWakesWhenPeerClosesFullQueue` (tests/test_rpc.cpp:1022-1072) sleep 10 ms before closing, so the waiter is almost always already parked and the race window is never exercised. mpcabi_rpc_tests also has no CTest TIMEOUT.

Failure scenario: Thread A calls `receive(Server, msg)` on an empty queue at the same moment the peer destroys its SharedChannel. A reads clientClosed==0. The peer stores 1 and broadcasts before A is registered. A then blocks in pthread_cond_wait or WaitForSingleObject(INFINITE) and never returns. In RPC the Stop message usually hides this for server workers. A producer blocked on a full queue during peer teardown, or any direct SharedChannel user, hangs.

Suggested fix: In close(), lock each queue's mutex around the flag store and the notifies, or at least lock and unlock it between the store and the notifies. Add a stress test with a bounded timeout that races close() against receive() and send() entry many times.

## [unverified] [medium] waitForReturn can drop a final Return queued just before peer close; no test covers draining after close
include/mpcabi/rpc/runtime.hpp:977 (scope tests)

`waitForReturn` polls `tryReceiveForWait()`. When that returns false, it throws as soon as `channel_.peerClosed(side_)` is true (runtime.hpp:977-984). The two reads are not atomic together. If the peer enqueues the Return and then publishes closure between them, the caller throws TransportError while its Return is still in the queue. docs/synchronization.md ('the final return cannot be lost merely because teardown follows immediately afterward') and the CHANGELOG ('drain messages queued before close') claim this cannot happen. No test enqueues a response and closes the channel while a caller is waiting. The multiprocess and readme stop flows hit it only by chance.

Failure scenario: The client calls shutdownServer(). Its thread finds the queue empty in tryReceive and is preempted. The server worker enqueues the Return, the server main loop sees gStopRequested, Server teardown joins the worker, and ~SharedChannel publishes serverClosed. The client resumes, sees peerClosed()==true and throws 'peer closed shared channel while waiting for RPC response'. In the suite this shows up as an intermittent 'server stop client failed with exit code 1' from PeerServerProcessGuard::stop (tests/test_multiprocess.cpp:124-129).

Suggested fix: After seeing peerClosed()==true, call tryReceive once more and throw only if it is still empty. Closure is published with release ordering after the final enqueue, so one re-check is enough. Add a deterministic test: enqueue a Return on the server side, close it, then call waitForReturn on the client and expect the value.

## [unverified] [medium] Server readiness is a fixed 200 ms sleep, and clients do not retry opening the listener
tests/test_multiprocess.cpp:100 (scope tests)

PeerServerProcessGuard sleeps 200 ms after spawning the server (test_multiprocess.cpp:100). ProcessGuard sleeps 1500 ms (test_readme_example.cpp:59, test_vector_math_example.cpp:88). The clients then call Rpc::connect. Its ClientConnector opens `<endpoint>.listener` with SharedMemory::openExisting and throws immediately if the object does not exist yet (include/mpcabi/rpc/listener.hpp:452, 530-533); HandshakeTimeout only covers the initialization wait after the open succeeds. The fault clients open `<endpoint>.fault.info` the same way, with no retry (multiprocess_peer.cpp:607, 668, 693). Under load the server can miss the window, the client exits 1, and the test fails spuriously. Typical load sources are ctest -j, sanitizer or valgrind builds, and slow VMs. For RejectsFaultOutsideRegisteredHeap the same race produces a spurious pass instead (see the exit-code finding).

Failure scenario: Run `taskset -c 0 ctest -j8`, or run the suite under `stress-ng --cpu $(nproc)`. MultiprocessRpc.CallsAcrossProcesses intermittently fails with 'basic client failed with exit code 1', and stderr shows 'multiprocess_peer failed:' followed by the shm_open/OpenFileMapping open error.

Suggested fix: Replace the sleep with an explicit readiness handshake. For example, the server writes a line to stdout that the harness reads, or creates a ready event or file after the Server is constructed. Alternatively, retry openExisting or connect in the peers until a deadline.

## [unverified] [low] Negative and unclean-exit tests accept any non-zero exit code, so they pass without exercising their scenario
tests/test_multiprocess.cpp:86 (scope tests)

`requireFailureOrUnsupportedExit` (test_multiprocess.cpp:79-90) rejects only exit code 0. The negative fault client returns EXIT_FAILURE in several unrelated cases, all indistinguishable from the expected access-violation crash: when the info block never becomes ready (multiprocess_peer.cpp:672), when openExisting throws (main's catch, line 813), and when the invalid read did not fault at all (line 687). `SurvivesUncleanClientExitAndAcceptsNextClient` and `ServerKeepsAcceptingWhenOneSessionMutexOwnerDies` only check `exitCode != EXIT_SUCCESS` (lines 200, 213). The peer uses 66 and 67 specifically to signal that it really connected, or really locked the session mutex, before dying. A client that failed to connect (exit 1) passes, and the test then exercises only the healthy client.

Failure scenario: Change the ChannelState layout so that `openExisting(sessionEndpoint, sizeof(ChannelState))` in runDieHoldingSessionMutexClient throws a size mismatch. The client exits 1 after 5 s, the test still passes, and the dead-owner case is never tested. Likewise, a fault server that starts late makes the negative client exit 1 at openExisting, and the test reports success.

Suggested fix: Assert exact codes: 66 and 67 for the crash clients. For the negative fault client, expect 128+SIGSEGV/SIGBUS on POSIX and 0xC0000005 on Windows. Make the 'read succeeded' path return a distinct code that the harness rejects, and keep 77 as the only accepted 'unsupported' code.

## [unverified] [low] Wall-clock-dependent assertions, and a shim assertion failure with live threads aborts the whole binary
tests/test_thread.cpp:166 (scope tests)

`SharedConditionVariableNotifyOneWakesOneWaiter` (test_thread.cpp:138-173) assumes both waiters are parked 10 ms after start, and that exactly one has finished 20 ms after notifyOne. If waiter1 has not reached wait() yet, it sees ready==true and finishes too, so the count is 2. If the woken waiter is not scheduled within 20 ms, the count is 0. POSIX also allows pthread_cond_signal to wake more than one waiter, and allows spurious wakeups. Other tests have wall-clock upper bounds: ListenerConnectTimeoutUsesOneTotalDeadline requires elapsed < 250 ms for an 80 ms timeout (test_rpc.cpp:979), and ListenerStopClosesPendingClientWithoutWaitingForTimeout requires < 500 ms (test_rpc.cpp:1018). Shim assertions throw, so a failure in any of these tests, or in other threaded tests (test_rpc.cpp:314, 1007; test_heap_posix.cpp:170), unwinds past a joinable std::thread and calls std::terminate. The executable then aborts: the '[ FAILED ]' line, the assertion and all remaining tests are lost.

Failure scenario: Run mpcabi_thread_tests under `stress-ng --cpu $(nproc)`. NotifyOneWakesOneWaiter intermittently sees completed==2, and the process aborts (SIGABRT, or exit code 3 on Windows) instead of reporting a test failure.

Suggested fix: Have each waiter increment a counter under the mutex just before wait(), and notify only after it reaches 2. Assert 'at least one now, all after notifyAll' rather than an exact count at a fixed time. Keep timing checks lower-bound-only or generous. Join threads in a scope guard so failures are reported.

## [unverified] [low] Thread tests use fixed names that become shared Windows kernel objects across concurrent test runs
tests/test_thread.cpp:27 (scope tests)

On Windows, SharedPriorityMutexRef and SharedConditionVariableRef open named kernel objects in the session namespace: CreateMutexA(word.name) and CreateSemaphoreA(name + ".cv.sem") (src/thread/windows/shared_sync.cpp:111, 157). test_thread.cpp hard-codes the names ("mpcabi.thread.mutex", "mpcabi.thread.condition", "mpcabi.thread.notify_one.condition", and others at lines 27, 40, 57-58, 83-84, 114, 133, 142-143, 178). Every other suite adds a timestamp to its names. Two mpcabi_thread_tests.exe processes in the same logon session share these mutexes and semaphores, while each keeps its own `waiters` and `sequence` counters. Examples are Debug and Release suites run in parallel, two checkouts, or two CI agents on one host. One process's ReleaseSemaphore can then wake the other process's waiter. The intended waiter blocks forever in waiter.join(), or NotifyOneWakesOneWaiter sees a wrong count. The thread suite has no CTest TIMEOUT property.

Failure scenario: In two terminals, run `ctest -C Debug -R thread --repeat until-fail:200` and `ctest -C Release -R thread --repeat until-fail:200` at the same time. Eventually Thread.SharedConditionVariableRefUnblocksWaiter or NotifyAllUnblocksAllWaiters hangs until --timeout fires, or forever without it.

Suggested fix: Build the names from a per-process unique prefix (pid plus timestamp), as the other suites do. Consider adding a TIMEOUT to the library tests in mpcabi_add_library_test.

## [unverified] [low] Killed peers leave POSIX shared-memory objects behind, and harness cleanup cannot run before the CTest timeout
tests/support/process_posix.cpp:147 (scope tests)

`ChildProcess::terminate()` sends SIGTERM, then SIGKILL, to peer servers on every failure path (process_posix.cpp:143-155, reached from the PeerServerProcessGuard and ProcessGuard destructors). The peers' Listener, SharedChannel and SharedHeap destructors never run. So `<endpoint>.listener`, `<endpoint>.session.N` (each a multi-MiB ChannelState), `<heap>.heap.control`, `<heap>.heap.segment.N` and `.fault.info` stay in /dev/shm. Only ServerKeepsAcceptingWhenOneSessionMutexOwnerDies unlinks by prefix (test_multiprocess.cpp:217), and only when it succeeds. The readme and vector-math harnesses do not link shared_memory_cleanup at all (tests/CMakeLists.txt:82-87, 101-106). The readme and vector-math harnesses also wait up to 60 s per child (test_readme_example.cpp:24-31, test_vector_math_example.cpp:21-24) under a CTest TIMEOUT of 60 s (tests/CMakeLists.txt:98, 133). Sanitizer builds of the multiprocess suite likewise use 60 s per child against TIMEOUT 60 (test_multiprocess.cpp:28-35, CMakeLists.txt:156). So when a child hangs, CTest kills the test process tree before the harness can report 'timed out' or clean up. Names are unique per run, so nothing ever reclaims the leftovers.

Failure scenario: On Linux, make the readme trivial client hang, or run on a machine slow enough that it exceeds about 58 s. CTest kills mpcabi_readme_example_tests at 60 s, and the server's mpcabi_readme_*.listener and .session.* objects remain in /dev/shm. They accumulate with every such run.

Suggested fix: Keep per-child timeouts well below the CTest TIMEOUT. After terminating a peer, unlink everything with the test's unique prefix: link shared_memory_cleanup into all multiprocess harnesses and call it from the guard destructors. Optionally, make peers watch their parent (PR_SET_PDEATHSIG or stdin EOF) and shut down cleanly.

