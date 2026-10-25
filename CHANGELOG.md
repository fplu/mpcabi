# Changelog

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow
[Semantic Versioning](https://semver.org/spec/v2.0.0.html): while the major version is 0, a minor release may change
the API, the wire protocol and the heap layout ([compatibility](docs/reference/compatibility.md)).

## [Unreleased]

## [0.1.0] - 2026-10-25

The first public release, after a private 0.x series up to 0.17.2, whose users migrate with
[How to migrate from 0.17 to 0.1.0](docs/migration.md).

**Compatibility.** Wire protocol 5 and heap layout version 3 replace 4 and 1, so a process of the private series cannot
connect to a 0.1.0 process or open its heap, nor the reverse. The C API has one status enumeration and other function
names. `find_package(mpcabi 0.1)` accepts only 0.1.x. Every module of a process, and every process that connects to
another or shares a heap, needs the same limits.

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
- The examples `minimal`, `tutorial`, `heap_proxy` (the former `readme`) and `c_facade`, a C facade over the C++ client
  that C programs and Python's ctypes load.
- Documentation: getting started, sharp bits, guides, concepts, reference pages and troubleshooting.

### Changed

- An empty call takes 7.22 instead of 15527 microseconds on Windows, and 60.88 instead of 1164 on Linux, on the
  machine of the [README](README.md#performance): a waiting thread sleeps in the kernel instead of polling.
- The rpc layer runs on a new transport: one listener per endpoint, one control block per connection, and one link
  with two single-slot mailboxes per calling thread and connection, instead of session channels with queues.
- The calls of one `Client` run at once, each client thread with a server thread of its own, instead of one after
  another. A callback handler runs on the client thread whose call fires it, or on a thread of the `Client`, instead
  of on the registering thread.
- `connect()` waits for the server to start, up to the handshake timeout of 10 s by default.
- A call fails when its server dies, at once on Windows and within one liveness period on Linux, instead of waiting
  forever. A server that hangs but lives is not detected.
- `Server::requestStop()` never blocks and works in a server function, and the calls in progress finish.
  `Client::close()` fails the calls in progress on other threads.
- The `Server` serves a copy of the `FunctionCollection`.
- Callback stubs pass pointer arguments as they are; only the strings that a `CopyCString` names travel with a copy.
- Every exception of an rpc entry point is an `RpcError`: `os::Error`, `std::system_error` and `std::bad_alloc` are
  translated, and an invalid endpoint name raises `RpcError` (`InvalidName`).
- Heap `malloc()` and `calloc()` are `noexcept` and return null with the last error set. `ServerHeap` and `ClientHeap`
  throw only `HeapError`, whose `code()` is a `LastErrorCode`.
- `CallbackPolicy<T>::onFailure()` takes a `LastErrorCode` before the message, `thread::SharedMutexRef` the object
  name, role and access after the word, and `os::mapSharedMemoryAtNoThrow()` the object namespace after the name.
- Heap payloads are 16-byte aligned on every platform. The allocator checks its records before it uses them, and
  records that fail a check retire the heap for every process. The heap lock reports the death of its owner: the heap
  goes on when its records are consistent, and retires otherwise.
- Heap creation and open no longer poll: a Linux heap appears only once complete, and a Windows opener waits up to
  `HeapOptions::openTimeout` for its owner.
- Larger default limits. A name that does not fit fails instead of being cut, and endpoint and heap names take up to
  127 characters.
- The default stack is 64 KiB, was 8 KiB, and rounds up to a multiple of 64; `MPCABI_MAX_STACK_BYTES`, 16 MiB by
  default, bounds it and sizes no buffer. Every shared object takes its full size when it is created, 264576 bytes for
  a link with the default stack.
- A success leaves the last error as it was.
- Library threads block asynchronous signals and are named `mpcabi-acc`, `mpcabi-n`, `mpcabi-s`, `mpcabi-m` and
  `mpcabi-cb`.
- Every C++ declaration sits in an inline namespace named after the limits, so objects built with other limits do not
  link.
- One fault backend runs per process while a heap or a `FaultMappingGuard` uses it. The userfaultfd service sleeps
  until a fault arrives; without privilege it runs in its user mode, where a system call on a segment that is not
  mapped yet fails until `refresh()`. The signal backend hooks `SIGSEGV` only.
- POSIX mutexes use priority inheritance only with `MPCABI_POSIX_PRIORITY_INHERITANCE=1`.
- One library, `mpcabi`, static or shared, replaces the four; `mpcabi::os`, `::thread`, `::rpc` and `::heap` remain as
  interface targets. mpcabi needs CMake 3.25 or later and x86-64, Debug libraries take the postfix `d`, and
  executables go to `<build>/bin`.

### Removed

The [migration guide](docs/migration.md#source-changes) gives the replacement of each.

- `Rpc`, `Remote`, the former constructors of `Server`, `Remote::get<T, TSlot>()`, `Runtime`, `CallbackLease`,
  `LocalFrame`, `ParentRecord`, `ServerSessionThread`, `ChannelSide`, `ManualCall(Runtime&)`, `Server::runtimeHandle()`
  and the `runtime()` members of `Remote`, `Server`, `CallWriter` and `CallReader`.
- `StackBytes`, `QueueCapacity`, `HandshakeTimeout`, `DefaultOperationTimeoutMs`, `MaxQueueMessageCount`,
  `DefaultQueueMessageCount`, `DefaultServerQueueCapacity`, `MaxPendingMessageCount`, `MaxCallbackBindingCount`,
  `MaxPendingConnectionCount`, `AbiMarker`, `ChannelMagic` and `ListenerMagic`.
- `TypeRegistry`, `CallbackTypeEntry`, `registerCallbackSlot()`, `CallbackStubSet::registerInto()`,
  `FunctionCollection::dispatch()` and the `registry()` accessors.
- `RemoteCallbackGuard`, `ManualRemoteFunction`, `ManualCall::push(values, count)`, `CallWriter::push(values, count)`
  and `CallWriter::performCopyBacks()`.
- `CallbackCall::pointerInfo()`, `PointerInfo`, `PointerLocation`, `resolveNullTerminated()`, `resolveBuffer()`,
  `copyNullTerminatedFromRemote()`, `copyBufferFromRemote()` and their `try` forms.
- `CallbackStub`, `CallbackStore`, `CallbackBinding`, `CallbackObject`, `CallbackDescriptor`, `MaterializedCallback`,
  `CallbackPointerCopy`, `CallbackTypeId`, `CallbackObjectId`, `CallbackSlotIndex`, `NoCallbackTypeId`,
  `NoCallbackObject`, `CallbackObjectDispatch`, `CallbackObjectDestroy`, `CallbackDispatchFunction`, `FunctionEntry`,
  `FunctionTraits`, `FunctionBytes` and `FunctionDispatch`.
- `SharedStack`, `StackBlock`, `StackOffset` and `CopyBackRecord`, and the overloads that take them.
- `SharedChannel`, `Listener`, `ListenerState`, `ListenerSlot`, `ListenerSlotState`, `ClientConnector`,
  `AcceptedSession`, `checkedEndpointName()`, `initializeListenerState()`, `WireMessage`, `WireQueue`, `ChannelState`,
  `MessageHeader`, `MessageKind`, `isRequestKind()`, `ConversationId`, `FrameId`, `LogicalThreadId` and `NoFrame`.
- The headers `<mpcabi/rpc/channel.hpp>`, `function_traits.hpp`, `ids.hpp`, `listener.hpp`, `remote.hpp`,
  `runtime.hpp`, `stack.hpp` and `wire.hpp`, `<mpcabi/thread/context.hpp>`, `event.hpp` and `shared_sync.hpp`, and
  `<mpcabi/heap/allocator_algorithm.hpp>` and `shared_structs.hpp`.
- The `mpcabi::` spellings of the rpc names, and the `const char*` constructors of the rpc exceptions.
- `thread::ThreadContext`, `currentThreadContext()`, `setCurrentThreadContext()`, `thread::ManualResetEvent`,
  `SharedPriorityMutexWord`, `SharedPriorityMutexRef`, `SharedPriorityMutexGuard`, `SharedPriorityProtocol`,
  `SharedConditionVariableWord`, `SharedConditionVariableRef`, `SharedEventWord`, `SharedEventRef`,
  `MaxSharedSyncNameBytes`, `SharedPriorityMutexNativeBytes`, `SharedConditionVariableNativeBytes`,
  `initializeSharedMutex()`, `initializeSharedPriorityMutex()`, `initializeSharedConditionVariable()`,
  `initializeSharedEvent()`, `prepareSharedPriorityMutexWordStorage()`, `prepareSharedConditionVariableWordStorage()`
  and `prepareSharedEventWordStorage()`.
- `heap::HeapErrorCode`; `SharedHeap::createNewAt()`, `createOrOpenAt()`, `openExistingServerHeapAt()`,
  `fixedLayoutOfExistingServerHeap()`, `supportsRawPointers()` and `SharedHeapFixedLayout`; the layout and allocator
  types `HeapControlBlock`, `SegmentRecord`, `SegmentHeader`, `BlockHeader`, `AllocatorSegmentView`,
  `AllocatorRequest`, `AllocatorResult` and `AllocatorAlgorithmContract`; the fault registry's
  `FaultAddressResolution`, `FaultMappedHeapWindow`, `probeFaultAddress()`, `resolveFaultAddress()`,
  `registeredFaultMappedHeapCount()`, `registerFaultMappedHeap()`, `unregisterFaultMappedHeap()`,
  `noteFaultMappedSegment()` and `snapshotFaultMappedHeapWindows()`; and `os::RawSharedMemoryMapping::nativeHandle`.
- `os::SharedMemory::createOrOpenAt()`, and `<mpcabi/os/shared_initialization.hpp>` with
  `acquireSharedInitialization()`, `SharedInitializationState`, `SharedInitializationRole` and their functions.
- `<mpcabi/heap/c_api.h>` and `<mpcabi/c_api/error.h>`, with `mpcabi_heap_status`, `mpcabi_error_code` and their
  enumerators, `mpcabi_clear_last_error()`, `mpcabi_heap_create_at()`, `mpcabi_heap_open_existing_server_heap()` and
  its `_at` form, `mpcabi_heap_destroy()`, `mpcabi_heap_fixed_base_address()`, `mpcabi_heap_supports_raw_pointers()`
  and `MPCABI_C_API_NOEXCEPT`.
- The separate libraries `mpcabi_os`, `mpcabi_thread` and `mpcabi_heap`.

### Fixed

- C heap handles never installed the fault backend; every heap now takes a reference on it.
- userfaultfd: a second `FaultMappingGuard` failed with `EBUSY`, and parts of a heap window that were neither mapped
  nor registered read as zero pages; a window stays inaccessible until the backend has registered it.
- An endpoint name that left no room for the names of its objects passed the `Server` constructor, and then every
  connect failed; every name that an endpoint needs fits, or the endpoint is refused at once.
- `<mpcabi/rpc.hpp>` after `<windows.h>` needed `NOMINMAX`.
- A `get()` with an invalid name rebound the shared trampoline of its signature, so earlier pointers called the cut
  name and, once their `Remote` closed, freed memory; a second `get()` of one signature retargeted the first pointer.
- A `Server` kept a reference to the caller's `FunctionCollection` and `CallbackStubs`, which a temporary left
  dangling.
- A `bool` argument was bit-cast from the peer's byte, undefined for bytes other than 0 and 1; it is read as a byte
  compared with 0.
- A function of `Remote::getManual()` kept a raw `Runtime*`, so a call after `close()` used freed memory; a
  `ManualFunction` fails with `TransportError` (`Closed`).
- `ManualCall::push(value)` put the value among the arguments and shifted every argument after it.
- A `ManualCall` invoked twice applied the copy-backs of its first `invoke()` again.
- A callback stub that a server function kept called the client whose call the server dispatched at that moment; a
  stub calls the client of its registration, from any server thread.
- `registerCallback()` held a mutex across its call to the server, which deadlocked with handlers that registered
  callbacks, and changed the callback-type registry without a lock while other threads read it.
- Registering one handler object again returned the earlier registration, and a new handler at the address of a
  destroyed one ran the old copy; each registration is distinct.
- Callback stubs copied every `char*` argument up to its terminator, reading past binary and output buffers.
- The copy-backs that the traits of a callback argument registered were never applied; they are once the handler
  returned.
- Two stub sets of one callback type, or a smaller one, made a stub run the handler of another registration; the
  stubs of a type form one table whose capacity is the largest set.
- A `Remote` destroyed callback handlers while it held a mutex, so a handler whose destructor reset a guard of the
  same `Remote` deadlocked on Linux; handlers are destroyed outside library locks.
- A `RemoteCallbackGuard` kept the address of its `Remote`, so moving the `Remote` left the guard pointing to freed
  memory; a `CallbackGuard` refers to the connection and does nothing once its `Client` is gone.

### Security

- The private series used the head and tail of its message queues, which a peer can write, as indices without checking
  them. 0.1.0 checks a copy of each field of its metadata before use, so a peer that damages it breaks a link or a
  connection, or retires a heap, instead of leading mpcabi out of bounds ([trust model](SECURITY.md#trust-model)).

[Unreleased]: https://github.com/fplu/mpcabi/compare/v0.1.0...HEAD
[0.1.0]: https://github.com/fplu/mpcabi/releases/tag/v0.1.0
