# How to migrate from 0.17 to 0.1.0

Move a program written for the private 0.17 releases to 0.1.0, the first public release. The old code is that of
0.17.2, and the new code comes from [tests/docs/migration.cpp](../tests/docs/migration.cpp).

## Before you start

- Upgrade every process that connects to another or shares a heap with it, at once. A 0.1.0 client finds no listener
  of a 0.17.2 server, whose object has another name, and fails after its handshake timeout:

  <!-- message -->
  ```text
  no listener of endpoint <endpoint> answered within the handshake timeout: <os message>
  ```

  A 0.17.2 client fails at once against a 0.1.0 server. Neither version opens a heap that the other created, whose
  layout version differs.
- Rebuild every module of a process against 0.1.0, configured with the same limits
  ([how to corrupt](how-to-corrupt.md#mixing-builds)).
- Check the platform: Windows 10 version 1803 or later, or Linux, on x86-64, with CMake 3.25 or later
  ([platforms](reference/platforms.md)).

## Source changes

The `Rpc` facade is gone: the names live in `mpcabi::rpc`. A 0.17 server:

<!-- illustrative -->
```cpp
mpcabi::Rpc::FunctionCollection functions{};
functions.bind("add", &add);
functions.bind("work", &work);
const mpcabi::CallbackStubs stubs{mpcabi::CallbackStubSet<OnProgress, 4U>{"OnProgress"}};
mpcabi::Rpc::Server server{endpoint, functions, stubs};
```

becomes:

<!-- snippet: tests/docs/migration.cpp#server -->
```cpp
rpc::FunctionCollection functions;
functions.bind("add", &add);
functions.bind("work", &work);
rpc::ServerOptions options{};
options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnProgress, 4>{"OnProgress"}};
rpc::Server server{endpoint, functions, options};
```

A 0.17 client:

<!-- illustrative -->
```cpp
mpcabi::Rpc::Remote remote = mpcabi::Rpc::connect(endpoint, mpcabi::UseTypes<>{});
const auto remoteAdd = remote.get<int (*)(int, int)>("add");
const int sum = remoteAdd(40, 2);
const mpcabi::RemoteCallbackGuard<OnProgress> onProgress = remote.registerCallbackWithGuard<OnProgress>(
    "OnProgress", [&progress](mpcabi::CallbackCall&, const std::uint64_t percent) { progress = percent; });
remote.get<void (*)(OnProgress)>("work")(onProgress.get());
```

becomes:

<!-- snippet: tests/docs/migration.cpp#client -->
```cpp
rpc::Client client = rpc::connect(endpoint);
const auto remoteAdd = client.get<int (*)(int, int)>("add");
const int sum = remoteAdd(40, 2);
const rpc::CallbackGuard<OnProgress> onProgress = client.registerCallbackWithGuard<OnProgress>(
    "OnProgress", [&progress](rpc::CallbackCall&, const std::uint64_t percent) { progress = percent; });
client.get<void (*)(OnProgress)>("work")(onProgress.get());
```

A manual call took the `Runtime` of a `Remote`, as in
`mpcabi::ManualCall<std::size_t> call{remote.runtime(), "length"}` with `call.push("hello", 6U)`. It now takes the
`Client`, `push(values, count)` is `pushArray()`, and `pushCString()` and `pushOutput()` push a string and a buffer to
copy back:

<!-- snippet: tests/docs/migration.cpp#manual -->
```cpp
rpc::ManualCall<std::size_t> call{client, "length"};
const std::size_t five = call.invoke(call.pushCString("hello"));

std::uint32_t values[4] = {};
const auto remoteFill = client.getManual<void (*)(std::uint32_t*, std::size_t)>(
    "fill", [](rpc::ManualCall<void>& manual, std::uint32_t* const buffer, const std::size_t count)
    { manual.invoke(manual.pushOutput(buffer, count)); });
remoteFill(values, 4U); // values holds 1 2 3 4
```

The headers:

| 0.17.2 | 0.1.0 | Note |
|---|---|---|
| `<mpcabi/rpc/remote.hpp>` | `<mpcabi/rpc/client.hpp>`, `<mpcabi/rpc/server.hpp>`, `<mpcabi/rpc/options.hpp>` | |
| `<mpcabi/rpc/channel.hpp>`, `<mpcabi/rpc/ids.hpp>`, `<mpcabi/rpc/listener.hpp>`, `<mpcabi/rpc/runtime.hpp>`, `<mpcabi/rpc/wire.hpp>` | Removed | The transport is internal |
| `<mpcabi/rpc/stack.hpp>` | `<mpcabi/rpc/traits.hpp>` | `CallWriter`, `CallReader`, `RemoteStackAddress`; the rest is internal |
| `<mpcabi/rpc/function_traits.hpp>` | Removed | Internal |
| `mpcabi/rpc/detail/fixed_string.hpp`, `handshake.hpp`, `validation.hpp`, `mpcabi/thread/detail/shared_sync_initialization.hpp` | Removed | Internal |
| `<mpcabi/thread/context.hpp>` | Removed | |
| `<mpcabi/thread/event.hpp>` | `<mpcabi/os/event.hpp>` | |
| `<mpcabi/thread/shared_sync.hpp>` | `<mpcabi/thread/shared_mutex.hpp>`, `<mpcabi/thread/wait_word.hpp>`, `<mpcabi/thread/error.hpp>` | |
| `<mpcabi/heap/allocator_algorithm.hpp>`, `<mpcabi/heap/shared_structs.hpp>` | Removed | Internal; `<mpcabi/heap.hpp>` no longer includes them |
| `<mpcabi/heap/c_api.h>`, `<mpcabi/c_api/error.h>` | `<mpcabi/c_api/heap.h>`, `<mpcabi/c_api/status.h>`, both in `<mpcabi/c_api.h>` | [C API](#c-api) |
| `<mpcabi/rpc.hpp>`, `<mpcabi/thread.hpp>`, `<mpcabi/heap.hpp>` | Kept | They include the new headers |

The C++ names; each name without a namespace in the first column was in `mpcabi`, and in the second it is in
`mpcabi::rpc`:

| 0.17.2 | 0.1.0 | Note |
|---|---|---|
| `Rpc`, `Rpc::FunctionCollection`, `Rpc::Server`, `Rpc::Remote` | `FunctionCollection`, `Server`, `Client` | |
| `Rpc::connect(endpoint, UseTypes<T...>, HandshakeTimeout)`, `Remote(endpoint, UseTypes<T...>, HandshakeTimeout)` | `connect(endpoint, options)`, `connect(endpoint, options, UseTypes<T...>)` | Returns a `Client`; `ConnectOptions::handshakeTimeout` |
| `Remote::get<T, TSlot>(name)` | `Client::get<T>(name)` | A `TSlot` argument fails a `static_assert` |
| `Remote::getManual<T>(name, encoder)`, `ManualRemoteFunction<T, E>` | `Client::getManual<T>(name, encoder)`, `ManualFunction<T, E>` | |
| `Remote::registerCallback()`, `registerCallbackWithGuard()`, `unregisterCallback()`, `close()` | The members of `Client` | `unregisterCallback()` can throw |
| `RemoteCallbackGuard<T>` with `remotePointer()` and `operator*` | `CallbackGuard<T>` | `get()` and `reset()` remain |
| `Remote::runtime()`, `Server::runtime()`, `Server::runtimeHandle()`, `Runtime`, `CallbackLease`, `LocalFrame`, `ParentRecord` | Removed | `Runtime::currentStackPointer()` is `currentStackPointer()`, `resolveCallbackPointer()` is `CallWriter::resolveCallback()` |
| `Server(endpoint, collection, StackBytes, QueueCapacity)`, `Server(endpoint, collection, CallbackStubs, StackBytes, QueueCapacity)` | `Server(endpoint, functions, options)` | `ServerOptions::stackBytes`, `ServerOptions::callbackStubs` |
| `StackBytes`, `QueueCapacity`, `ServerSessionThread`, `HandshakeTimeout`, `DefaultOperationTimeoutMs` | `ServerOptions::stackBytes`, the `handshakeTimeout` of the options, `DefaultHandshakeTimeoutMs` | No queue exists |
| `MaxQueueMessageCount`, `DefaultQueueMessageCount`, `DefaultServerQueueCapacity`, `MaxPendingMessageCount`, `MaxCallbackBindingCount`, `MaxPendingConnectionCount`, `AbiMarker`, `ChannelMagic`, `ListenerMagic` | Removed | |
| `MaxStackBytes`, `DefaultStackBytes`, `MaxStackAlignment`, `MaxFunctionPointerBytes`, `MaxFunctionNameBytes`, `MaxEndpointNameBytes`, `MaxFunctionCount`, `MaxCallbackTypeNameBytes`, `MaxCallbackTypeCount`, `MaxCallbackSlotCount`, `MaxCallbackObjectCount`, `MaxCallbackPointerCopyCount`, `MaxFrameDepth`, `DefaultHandshakeTimeoutMs` | The same names | Limits come from CMake options ([CMake](#cmake)) |
| `ProtocolVersion` | `mpcabi::ProtocolVersion` | In `<mpcabi/version.hpp>`; 5, was 4 |
| `RpcError`, `StackError`, `CallbackError`, `TransportError` | The same names, and `RemoteError` | Built from a `LastErrorCode` and a message, not a `const char*` alone; read with `code()` |
| `TransferKind`, `IpcTypeTraits`, `UseTypes`, `writeArgument()`, `readArgument()`, `ByteView`, `CallbackStubSet`, `CallbackStubs`, `CallbackCall`, `ManualCall`, `currentStackPointer()` | The same names | Specialize the traits in `mpcabi::rpc`; their `init` takes a `TypeRegistration&` |
| `TypeRegistry` with `registerCallbackType<T>(name)` | `TypeRegistration` with `registerCallbackType<T>(name)` and `add(CallbackStubSet)` | |
| `TypeRegistry::registerCallbackType<T>()`, `registerCallbackSlot()`, `initialize()`, `callbackTypeId()`, `callbackSlotCount()`, `callbackSlot()`, `callbackSlotCountById()`, `callbackSlotById()`, `callbackTypeById()`, `registry()` | Removed | A `CallbackStubSet` gives the stubs |
| `CallbackStubSet::registerInto()`, `CallbackStubs::registry()` | Removed | Pass the sets in `ServerOptions::callbackStubs` |
| `CallbackPolicy<T>::onFailure(message)` | `CallbackPolicy<T>::onFailure(code, message)` | Specializations change |
| `ManualCall(Runtime&, name)`, `ManualCall::push(values, count)` | `ManualCall(Client&, name)`, `pushArray(values, count)` | |
| `CallWriter::push(values, count)`, `performCopyBacks()`, `copyBackOnReturn(T*, StackBlock, count)` | `pushArray()`, `applyCopyBacks()`, `copyBackOnReturn(T*, RemoteStackAddress<T>)` | `pushArray()` returns a `RemoteStackAddress` |
| `CallWriter::runtime()`, `CallReader::runtime()`, `CallReader::pointer(StackOffset, count)` | Removed; `CallReader::pointer(RemoteStackAddress<T>)` | Writers and readers take a call context, not a `Runtime*` |
| `RemoteStackAddress<T>(StackOffset, count)` | `RemoteStackAddress<T>(offset, count)` | `offset()` returns a `std::size_t` |
| `CallbackCall::copyNullTerminatedFromRemote()`, `tryCopyNullTerminatedFromRemote()`, `copyBufferFromRemote()`, `tryCopyBufferFromRemote()` | `copyCString()`, `tryCopyCString()`, `copyBuffer()`, `tryCopyBuffer()` | A copy needs a `CopyCString` in the server's set |
| `CallbackCall::resolveNullTerminated()`, `tryResolveNullTerminated()`, `resolveBuffer()`, `tryResolveBuffer()` | `resolve()` or `tryResolve()` for heap pointers, `raw()` | `raw()` returns the pointer unchecked |
| `CallbackCall::pointerInfo()`, `PointerInfo`, `PointerLocation` | Removed | |
| `CallbackStub`, `CallbackStore`, `CallbackBinding`, `CallbackObject`, `CallbackObjectDispatch`, `CallbackObjectDestroy`, `CallbackDispatchFunction`, `CallbackTypeEntry`, `CallbackDescriptor`, `CallbackPointerCopy`, `MaterializedCallback` | Removed | |
| `CallbackTypeId`, `CallbackObjectId`, `CallbackSlotIndex`, `NoCallbackTypeId`, `NoCallbackObject`, `ConversationId`, `FrameId`, `LogicalThreadId`, `NoFrame` | Removed | |
| `FunctionTraits` (`ReturnType`, `ArgsTuple`, `Arity`), `FunctionBytes`, `FunctionDispatch`, `FunctionEntry` | Removed | |
| `FunctionCollection::dispatch()`, `FunctionCollection::registry()` | Removed | |
| `SharedStack`, `StackBlock`, `StackOffset`, `CopyBackRecord` | Removed | |
| `SharedChannel`, `ChannelSide`, `ChannelState`, `WireMessage`, `WireQueue`, `MessageHeader`, `MessageKind`, `isRequestKind()` | Removed | |
| `Listener`, `ListenerState`, `ListenerSlot`, `ListenerSlotState`, `AcceptedSession`, `ClientConnector`, `checkedEndpointName()`, `initializeListenerState()` | Removed | |
| `thread::ThreadContext`, `thread::currentThreadContext()`, `thread::setCurrentThreadContext()` | Removed | |
| `thread::ManualResetEvent` | `os::ManualResetEvent` | |
| `thread::SharedSyncError` | `thread::SharedSyncError` | In `<mpcabi/thread/error.hpp>` |
| `thread::SharedPriorityMutexWord`, `SharedPriorityMutexRef`, `SharedPriorityMutexGuard`, `SharedPriorityProtocol`, `MaxSharedSyncNameBytes`, `SharedPriorityMutexNativeBytes`, `SharedConditionVariableNativeBytes`, `prepareSharedPriorityMutexWordStorage()` | `thread::SharedMutexWord`, `SharedMutexRef`, `SharedMutexGuard` | Priority inheritance is the CMake option `MPCABI_POSIX_PRIORITY_INHERITANCE` |
| `thread::SharedMutexRef(word)` with `void lock()`, `initializeSharedMutex(word, name)`, `initializeSharedPriorityMutex(word, name)` | `SharedMutexRef(word, objectName, role, access)` with `LockResult lock()`, `initializeSharedMutexWord(word)` | The word has a new layout; the guard adds `result()`, `ownsLock()`, `markConsistent()`, `poison()`, `unlock()` |
| `thread::SharedConditionVariableWord`, `SharedConditionVariableRef`, `SharedEventWord`, `SharedEventRef`, `initializeSharedConditionVariable()`, `initializeSharedEvent()`, `prepareSharedConditionVariableWordStorage()`, `prepareSharedEventWordStorage()` | `thread::SharedWaitWord`, `SharedWaitWordRef`, `initializeSharedWaitWord()` | A futex-style word, not one for one |
| `heap::HeapErrorCode`, `HeapError(HeapErrorCode, message)`, `HeapErrorCode code()` | `mpcabi::LastErrorCode`, `HeapError(LastErrorCode, message)`, `LastErrorCode code()` | Same enumerator names |
| `heap::SharedHeap::createNewAt()`, `openExistingServerHeapAt()`, `createOrOpenAt()`, `fixedLayoutOfExistingServerHeap()`, `supportsRawPointers()`, `heap::SharedHeapFixedLayout` | `ServerHeap(name, reserved, segment, maxSegments, options)`, `ClientHeap(name, options)` | A base address goes in `HeapOptions::fixedBaseAddress`; every heap has a fixed address |
| `malloc()` and `calloc()` of the heaps, `heap::malloc()`, `heap::calloc()` | The same, `noexcept` and `[[nodiscard]]` | They return null instead of throwing |
| `heap::FaultAddressResolution`, `probeFaultAddress()`, `resolveFaultAddress()`, `registeredFaultMappedHeapCount()`, `FaultMappedHeapWindow`, `registerFaultMappedHeap()`, `unregisterFaultMappedHeap()`, `noteFaultMappedSegment()`, `snapshotFaultMappedHeapWindows()` | Removed | Heaps register themselves |
| `heap::HeapControlBlock`, `SegmentRecord`, `SegmentHeader`, `BlockHeader`, `AllocatorSegmentView`, `AllocatorRequest`, `AllocatorResult`, `AllocatorAlgorithmContract` | Removed | Internal |
| `os::mapSharedMemoryAtNoThrow(name, size, address)`, `os::RawSharedMemoryMapping::nativeHandle` | `mapSharedMemoryAtNoThrow(name, objectNamespace, size, address)`; removed | |
| `os::SharedMemory::createOrOpenAt()` | `createNewAt()` in the process that creates the object, `openExistingAt()` in the others | |
| `<mpcabi/os/shared_initialization.hpp>`: `acquireSharedInitialization()`, `SharedInitializationState`, `SharedInitializationRole` and their functions | Removed | mpcabi no longer uses them |

Every C++ declaration of mpcabi now sits in an inline namespace named after the limits, so a forward declaration of
an mpcabi type in your code no longer matches. The limits are CMake options, with larger defaults: `MaxFunctionCount`
and `heap::MaxHeapSegmentCount` are 256 (were 32), `MaxFunctionNameBytes` 128 (was 64), `MaxCallbackTypeCount` and
`MaxCallbackSlotCount` 64 (were 16), `MaxCallbackObjectCount` 256 (was 64), `MaxFrameDepth` 64 (was 32),
`os::MaxObjectNameBytes` and `heap::MaxHeapNameBytes` 128 (were 96) and `MaxStackBytes` 16 MiB (was 64 KiB);
`DefaultStackBytes` is 64 KiB (was 8 KiB) and `heap::DefaultAlignment` 16 (was `alignof(std::max_align_t)`). The C++
last error is public: `mpcabi::lastErrorCode()`, `lastErrorMessage()` and
`clearLastError()` replace the `mpcabi::detail` functions.

## Behavior changes

Code that still compiles can behave differently. mpcabi forwards arguments and pointers as before, unchecked
([trust model](../SECURITY.md#trust-model)); what changed:

| Change | What to check | Test |
|---|---|---|
| A client waits up to `ConnectOptions::handshakeTimeout` (10 s) for its server to start, instead of failing at once | Drop retries and sleeps before `connect()` | <!-- test: RpcConnections.ConnectStartedBeforeTheServerSucceeds --> |
| The calls of one client run at once, one server thread per client thread; 0.17 ran them one after another | Lock what server functions share; a server `thread_local` belongs to one client thread | <!-- test: RpcThreads.EachClientThreadKeepsAServerThreadOfItsOwn --> |
| A handler runs on the client thread whose call fires it, or on a thread of the `Client`, one per firing server thread, so handlers run at once; 0.17 ran them on the registering thread | Lock what handlers share | <!-- test: RpcCallbacks.KeptPointerRunsOnACallbackThreadInFiringOrder --> |
| A call that a handler of an asynchronous callback makes runs on the server thread that fired the callback | That server thread may run other server functions meanwhile | <!-- test: DocMigration.CallInsideAnAsynchronousCallbackRunsOnTheFiringThread --> |
| Registering one handler object twice gives two registrations | Unregister each one | <!-- test: Rpc.SameLvalueCallableGetsRegistrationsOfItsOwnUnguarded --> |
| A string argument of a callback travels as a pointer unless the server's `CallbackStubSet` names it in `CopyCString` | Add `CopyCString` where handlers read strings | <!-- test: RpcCallbacks.CStringsTravelRawUnlessTheSetCopiesThem --> |
| A callback argument's copy-back reaches the server | The server sees what the handler wrote | <!-- test: RpcCallbacks.CopyBackTraitWorksInACallback --> |
| The `Server` serves a copy of the `FunctionCollection` | Bind every function before building the `Server` | <!-- test: RpcFunctionCollection.ServerKeepsACopyOfTheCollection --> |
| Every exception of an rpc entry point is an `RpcError`; an invalid endpoint gives `InvalidName` instead of a `TransportError` | Catch `rpc::RpcError` and branch on `code()` (below) | <!-- test: RpcAllocation.ServerAndConnectRaiseRpcError --> <!-- test: DocMigration.EveryRpcFailureIsAnRpcError --> |
| `unregisterCallback()` throws for a callback that is not registered, or an empty `Client` | Catch it or unregister once | <!-- test: RpcCallbacks.SetCapacityHoldsAcrossClients --> |
| A blocked call fails when its server dies, at once on Windows and within one liveness period on Linux; 0.17 waited forever | Handle `TransportError` (`Closed`), whose outcome is unknown | <!-- test: TransportMultiprocess.BlockedCallFailsWhenTheServerIsKilledAndNotReaped --> |
| `requestStop()` never blocks and works in a server function; calls in progress finish, later ones fail with `TransportError` (`Closed`) | Stop from a server function instead of a polling loop | <!-- test: TransportLifecycle.RequestStopFromAServerFunction --> |
| `close()` fails the calls in progress on other threads and waits for the callback threads | Close outside the locks that handlers take | <!-- test: TransportLifecycle.CloseFromAnotherThreadFailsABlockedCall --> |
| A thread's first call sets up its link within the handshake timeout; the link closes when the thread exits; at most `ServerOptions::maxLinksPerConnection` (256) threads hold links | Release the links of long-lived pool threads | <!-- test: TransportCalls.ThreadExitClosesTheLinkAndTheServerThreadExits --> |
| A `Server` on the endpoint of a live server fails; the listener of a dead server is taken over | Stop the old server first | <!-- test: TransportConnect.SecondServerOnALiveEndpointFails --> |
| The default stack is 64 KiB (was 8 KiB) and rounds up to a multiple of 64; overflow is `StackError` (`Exhausted`) | Memory per link, and code that expected `RuntimeError` for an overflow | <!-- test: Rpc.ServerDefaultsUseExpectedSessionSizing --> |
| Every shared object takes its full size when created; with the default stack a link takes 264576 bytes | Memory of servers with many client threads | <!-- test: TransportLayout.ComputedSizesMatchThePlan --> |
| Metadata that a peer damaged breaks the link instead of producing a failure reply | Handle `TransportError` (`ProtocolMismatch`) | <!-- test: TransportValidation.UnknownMessageKindBreaksTheLink --> |
| A success leaves the last error as it was | Clear the last error before the call that you check | <!-- test: SharedHeapApi.SuccessDoesNotClearTheLastError --> |
| A name that does not fit fails instead of being cut; endpoint and heap names take up to 127 characters | Name lengths | <!-- test: Os.ObjectNamesAreRejectedAtTheConfiguredLimitInsteadOfCut --> |
| Library threads block asynchronous signals and are named `mpcabi-*` | Signal handling that relied on mpcabi's threads | <!-- test: TransportThreads.LibraryThreadsAreNamedBlockSignalsAndRunHooks --> |
| A child forked without exec cannot use the parent's connections | Fork before connecting, or exec | <!-- test: TransportMultiprocess.ForkChildCannotUseTheParentsConnection --> |
| Clients and servers close in a function that runs before the module unloads, never in `DllMain` or a static destructor of a DLL | Shutdown paths of DLLs | <!-- test: MultiprocessRpc.NamespaceScopeClientLetsMainReturn --> |
| Heap `malloc` and `calloc` return null with the last error set, instead of throwing (below) | Check the result | <!-- test: SharedHeapApi.MallocNeverThrows --> <!-- test: DocMigration.HeapMallocReturnsNullInsteadOfThrowing --> |
| Heap payloads are 16-byte aligned on every platform (heap layout version 3) | Structures that assumed 8 bytes with MSVC | <!-- test: SharedHeapLayout.PayloadsAre16ByteAligned --> |
| Heap `free` reports a pointer outside the heap, without a block header or already free, as `InvalidArgument` | The last error after `free` | <!-- test: SharedHeapApi.FreeOutsideTheHeapSetsInvalidArgument --> |
| A Linux heap appears only complete, and a Windows opener waits up to `HeapOptions::openTimeout` for its owner | Drop retries around `ClientHeap` | <!-- test: SharedHeapCreation.OpenWaitsForAnOwnerStillCreating --> |
| The heap lock reports its owner's death: the heap recovers or retires | Handle `Abandoned` | <!-- test: SharedHeapRecovery.HandlesAProcessKilledInsideAHeapCriticalSection --> |
| The signal backend hooks `SIGSEGV` only and passes other faults to the previous handler | Your own `SIGSEGV` and `SIGBUS` handlers | <!-- test: MultiprocessFaultMapping.SignalHookChainsToThePreviousHandler --> |
| Without privilege, userfaultfd maps a new segment on first touch but not inside a system call | Call `refresh()` before passing heap memory to one | <!-- test: SharedHeapFaultMapping.SystemCallsSucceedOnLazySegmentsAfterRefresh --> |
| POSIX mutexes use no priority inheritance unless `MPCABI_POSIX_PRIORITY_INHERITANCE=1` | Real-time code | <!-- test: SharedMutex.PriorityInheritanceRefusesOtherPidNamespaces --> |

A failed call throws an `RpcError` whose `code()` says why:

<!-- snippet: tests/docs/migration.cpp#errors -->
```cpp
rpc::ConnectOptions options{};
options.handshakeTimeout = std::chrono::milliseconds{100};
try
{
    rpc::Client client = rpc::connect(endpoint.c_str(), options);
    std::printf("%d\n", client.get<int (*)(int, int)>("add")(40, 2));
}
catch (const rpc::RpcError& error)
{
    // Branch on the code; the text may change in any release.
    if (error.code() == mpcabi::LastErrorCode::Timeout)
    {
        std::fprintf(stderr, "no server: %s\n", error.what());
    }
}
```

A heap that has no room returns null:

<!-- snippet: tests/docs/migration.cpp#heap -->
```cpp
mpcabi::heap::ServerHeap heap{name.c_str(), 262144U, 65536U, 4U};
void* const block = heap.malloc(1048576U); // more than one segment holds
if (block == nullptr)
{
    std::fprintf(stderr, "%s\n", mpcabi::lastErrorMessage());
}
```

## C API

One status enumeration replaces two, and every fallible function returns it:

| 0.17.2 | 0.1.0 | Note |
|---|---|---|
| `mpcabi_error_code`, `mpcabi_heap_status` | `mpcabi_status` | |
| `mpcabi_error_none` | `mpcabi_status_ok` | |
| `mpcabi_error_invalid_argument`, `_timeout`, `_invalid_name`, `_protocol_mismatch`, `_exhausted`, `_os_error`, `_runtime_error` | `mpcabi_status_` with the same suffixes and values | New: `_abandoned` 8, `_closed` 9, `_remote_error` 10 |
| `mpcabi_heap_status_ok`, `mpcabi_heap_status_invalid_argument` | `mpcabi_status_ok`, `mpcabi_status_invalid_argument` | |
| `mpcabi_heap_status_exhausted` (2), `mpcabi_heap_status_os_error` (3), `mpcabi_heap_status_error` (4) | `mpcabi_status_exhausted` (5), `mpcabi_status_os_error` (6), `mpcabi_status_runtime_error` (7) | The values change; a heap also returns `timeout`, `invalid_name`, `protocol_mismatch` and `abandoned` |
| `mpcabi_error_code mpcabi_last_error_code(void)` | `mpcabi_status mpcabi_last_error_code(void)` | |
| `mpcabi_clear_last_error()` | `mpcabi_last_error_clear()` | |
| `mpcabi_heap_create(name, reserved, segment, max, out)`, `mpcabi_heap_create_at(..., base, out)` | `mpcabi_heap_create(name, reserved, segment, max, options, out)` | `options` may be NULL; a base goes in `fixed_base_address` |
| `mpcabi_heap_open_existing_server_heap(name, out)`, `mpcabi_heap_open_existing_server_heap_at(name, base, out)` | `mpcabi_heap_open(name, options, out)` | |
| `void mpcabi_heap_destroy(heap)` | `mpcabi_status mpcabi_heap_close(heap)` | |
| `void mpcabi_heap_free(heap, pointer)` | `mpcabi_status mpcabi_heap_free(heap, pointer)` | |
| `mpcabi_heap_supports_raw_pointers(heap)` | Removed | Every heap has a fixed address |
| `uintptr_t mpcabi_heap_fixed_base_address(heap)`, `size_t mpcabi_heap_reserved_bytes(heap)`, `int mpcabi_heap_contains(heap, pointer)` | `mpcabi_heap_base_address(heap, &out)`, `mpcabi_heap_reserved_bytes(heap, &out)`, `mpcabi_heap_contains(heap, pointer, &out)` | They return a status and take a `const` handle |
| `mpcabi_heap_handle`, `mpcabi_heap_malloc()`, `mpcabi_heap_calloc()`, `mpcabi_last_error_message()` | Unchanged | |
| `MPCABI_C_API_NOEXCEPT` | `MPCABI_NOEXCEPT` | The functions also carry `MPCABI_API` and `MPCABI_CALL` |

A heap in C now:

<!-- snippet: tests/docs/c_api.c#heap -->
```c
mpcabi_heap_handle* heap = NULL;
// 256 KiB in segments of 64 KiB, default options.
if (mpcabi_heap_create(name, 262144U, 65536U, 4U, NULL, &heap) != mpcabi_status_ok)
{
    fprintf(stderr, "%s\n", mpcabi_last_error_message());
    return 1;
}
// malloc returns NULL and leaves the status in the last error.
char* const text = mpcabi_heap_malloc(heap, sizeof "hello");
if (text == NULL)
{
    fprintf(stderr, "%s\n", mpcabi_last_error_message());
    (void)mpcabi_heap_close(heap);
    return 1;
}
memcpy(text, "hello", sizeof "hello");
const mpcabi_status freed = mpcabi_heap_free(heap, text);
(void)mpcabi_heap_close(heap);
```

## CMake

| 0.17.2 | 0.1.0 | Note |
|---|---|---|
| Targets `mpcabi_os`, `mpcabi_thread`, `mpcabi_heap` (static) and `mpcabi_rpc` (interface), and their files such as `libmpcabi_os.a` and `mpcabi_os.lib` | One library `mpcabi` (`mpcabi::mpcabi`), static or shared by `BUILD_SHARED_LIBS`; `mpcabi::os`, `::thread`, `::rpc` and `::heap` remain as interface targets on it | No `TARGET_FILE` of the old targets; `libmpcabi.a` or `libmpcabi.so.0.1.0`, `mpcabi.lib` and `mpcabi.dll`, with postfix `d` in Debug |
| `cmake_minimum_required(VERSION 3.20)`, any host | 3.25; Linux, or Windows with MSVC or clang-cl; 64-bit x86-64 unless `MPCABI_ALLOW_UNTESTED_ARCHITECTURE` | |
| Fixed limits | `MPCABI_MAX_*` cache options when you configure mpcabi; a consumer that defines one with another value stops with `#error` | [Limits](reference/limits.md) |
| Targets `format`, `check-format`, `check-tidy`, `coverage` | Only with `MPCABI_ENABLE_DEV_TARGETS`, named `mpcabi-*` under a parent project | |
| `cmake/CheckTidy.cmake` input `MPCABI_TIDY_FILE_LIST` and its file `mpcabi_tidy_files.txt` | Reads `compile_commands.json` | |
| Every file of `include/` installed | Only `*.h` and `*.hpp`, and the generated `<mpcabi/config_values.hpp>` and `<mpcabi/export.h>` | A copy of `include/` alone no longer compiles |
| No pkg-config file | `mpcabi.pc` on Linux | |

`MPCABI_LINUX_FAULT_BACKEND`, `MPCABI_BUILD_TESTS`, `MPCABI_BUILD_EXAMPLES`, `MPCABI_INSTALL`,
`MPCABI_FORCE_GTEST_SHIM`, `MPCABI_ENABLE_COVERAGE`, the targets `mpcabi::os` to `mpcabi::heap` and the install
directories remain. `mpcabiConfig.cmake` adds `mpcabi_SHARED`, `mpcabi_LINUX_FAULT_BACKEND` and the `_FOUND` variable
of each component, and `mpcabiConfigVersion.cmake` uses `SameMinorVersion` instead of `SameMajorVersion`, so
`find_package(mpcabi 0.1)` accepts only 0.1.x. A project finds the package so:

<!-- snippet: examples/minimal/CMakeLists.txt#find-package -->
```cmake
if(NOT TARGET mpcabi::rpc) # mpcabi's own build defines it
    find_package(mpcabi 0.1 CONFIG REQUIRED)
endif()
target_link_libraries(mpcabi_minimal_server PRIVATE mpcabi::rpc)
target_link_libraries(mpcabi_minimal_client PRIVATE mpcabi::rpc)
```

## Step by step

1. Upgrade CMake, and replace `find_package(mpcabi 0.17 ...)` with `find_package(mpcabi 0.1 ...)`.
2. Configure every limit that you defined as a macro as an `MPCABI_MAX_*` option of mpcabi.
3. Replace `mpcabi::Rpc::` and the other `mpcabi::` rpc names with `mpcabi::rpc::`, and the removed rpc headers with
   `<mpcabi/rpc.hpp>`.
4. Give the `Server` its options and stub sets through `ServerOptions`, and get a `Client` from `rpc::connect()`.
5. Drop the `TSlot` argument of `get()`, and create manual calls from the `Client`.
6. Give handlers that read strings a `CopyCString` in the server's stub set, and replace `resolveBuffer()` and the
   other removed `CallbackCall` functions.
7. Catch `rpc::RpcError` and branch on `code()`; check the result of every heap `malloc` and `calloc`.
8. Replace the C status names and heap functions.
9. Check each [behavior change](#behavior-changes), then rebuild and deploy every peer together.
