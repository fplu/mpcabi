# C++ API

## Core set

[Getting started](../getting-started.md) uses each of these names. A program that calls another process needs the
first five; the others copy buffers into a call, receive callbacks and share a heap.

| Name | Does |
|---|---|
| `rpc::FunctionCollection::bind()` | names a function that a server serves |
| `rpc::Server` | serves a copy of a `FunctionCollection` on an endpoint until `requestStop()`; `run()` waits for the stop |
| `rpc::connect()` | opens a `Client` to the server of an endpoint |
| `rpc::Client::get<T>()` | gives a function pointer of type `T` that calls the server's function of that name; `get<T>(name, timeout)` bounds its calls, and a call past the timeout closes the `Client` ([threading](../concepts/threading.md#timeouts)) |
| `rpc::RpcError` | what a failed call throws; `code()` says why ([errors](errors.md)) |
| `rpc::FailureValue`, `rpc::Client::get<T>(name, standIn)` | make a failed call through a `noexcept` `T` report the way the C API does: through its status type, or through a stand-in per function ([errors](errors.md#report-failures-through-the-c-prototype)) |
| `rpc::Client::getManual<T>()`, `rpc::ManualCall` | give a function whose encoder pushes buffers into the call's stack and calls `invoke()` ([pass buffers](../guides/pass-buffers.md)) |
| `rpc::RemoteStackAddress`, `rpc::currentStackPointer()` | mark where a push put data in the call, and give the server function a pointer to it |
| `rpc::CallbackStubSet`, `rpc::Client::registerCallbackWithGuard<T>()`, `rpc::CallbackGuard` | declare a callback type's stubs on the server, and bind a client's handler to one of them ([callbacks](../guides/callbacks.md)) |
| `heap::ServerHeap`, `heap::ClientHeap` | create a heap and open it in another process at the same address ([shared heap](../guides/shared-heap.md)) |
| `heap::SharedHeapAllocator` | keeps a container's elements in a heap |

Calls carry arguments and pointers as they are, and mpcabi checks only its own data
([trust model](../../SECURITY.md#trust-model)). The [API reference](https://fplu.github.io/mpcabi/) documents each
declaration.

## Header map

A header under `mpcabi/<layer>/` declares its names in namespace `mpcabi::<layer>`, the others in `mpcabi`. Any mpcabi
target gives every header ([targets](cmake.md#targets)).

| Header | Declares |
|---|---|
| `mpcabi.hpp` | `mpcabi/rpc.hpp`, `mpcabi/heap.hpp`, `mpcabi/os.hpp`, `mpcabi/thread.hpp` and `mpcabi/version.hpp` |
| `mpcabi/rpc.hpp` | every header of `mpcabi/rpc/` |
| `mpcabi/rpc/client.hpp` | `Client`, `connect()` |
| `mpcabi/rpc/server.hpp` | `Server`, `currentConnection()` |
| `mpcabi/rpc/function_collection.hpp` | `FunctionCollection`, `TypeRegistration` |
| `mpcabi/rpc/options.hpp` | `ConnectOptions`, `ServerOptions`, `ThreadOptions`, `ClientStats`, `ServerStats`, `ConnectionId`, `NoConnection`, `ReleasedCallback` |
| `mpcabi/rpc/error.hpp` | `RpcError` and its subclasses `StackError`, `CallbackError`, `TransportError`, `RemoteError` |
| `mpcabi/rpc/callback.hpp` | `CallbackStubSet`, `CallbackStubs`, `CopyCString`, `CallbackCall`, `CallbackGuard`, `CallbackPolicy`, `FailureValue` |
| `mpcabi/rpc/manual_call.hpp` | `ManualCall`, `ManualFunction`, `currentStackPointer()`, `currentCString()` |
| `mpcabi/rpc/traits.hpp` | `IpcTypeTraits`, `TransferKind`, `UseTypes`, `CallWriter`, `CallReader`, `RemoteStackAddress` |
| `mpcabi/rpc/limits.hpp` | the RPC limits as constants, such as `MaxStackBytes` and `DefaultHandshakeTimeoutMs` |
| `mpcabi/heap.hpp` | every header of `mpcabi/heap/`, and `mpcabi/c_api/heap.h` |
| `mpcabi/heap/shared_heap.hpp` | `ServerHeap`, `ClientHeap`, `SharedHeap`, `HeapOptions`, and `malloc()`, `calloc()` and `free()` of a `SharedHeap` |
| `mpcabi/heap/allocator.hpp` | `SharedHeapAllocator`, a C++17 allocator that takes its storage from a heap ([shared heap](../guides/shared-heap.md#keep-a-container-in-the-heap)) |
| `mpcabi/heap/error.hpp` | `HeapError` |
| `mpcabi/heap/fault_mapping.hpp` | `FaultMappingBackend`, `configuredFaultMappingBackend()`, `faultMappingBackendAvailable()`, `FaultMappingGuard` |
| `mpcabi/heap/limits.hpp` | the heap limits and layout constants, such as `MaxHeapNameLength`, `DefaultAlignment` and `HeapLayoutVersion` |
| `mpcabi/last_error.hpp` | `LastErrorCode`, `lastErrorCode()`, `lastErrorMessage()`, `clearLastError()` |
| `mpcabi/version.hpp` | the `MPCABI_VERSION_*` macros, `ProtocolVersion`, `VersionInfo`, `version()` |
| `mpcabi/config.hpp` | the build-time limits as macros, and the namespace macros |
| `mpcabi/os.hpp` | every header of `mpcabi/os/` |
| `mpcabi/os/name.hpp` | `ObjectAccess`, `ObjectNamespace`, the name limits and name checks |
| `mpcabi/os/error.hpp` | `Error`, `ErrorKind` |
| `mpcabi/os/shared_memory.hpp` | `SharedMemory`, `SharedMemoryOptions`, and functions that map an object over a reserved range |
| `mpcabi/os/virtual_memory.hpp` | `VirtualAddressWindow`, a reserved address range |
| `mpcabi/os/liveness.hpp` | `LivenessToken`, `PeerWatch`, `ProcessIdentity` |
| `mpcabi/os/event.hpp` | `ManualResetEvent` |
| `mpcabi/thread.hpp` | every header of `mpcabi/thread/` |
| `mpcabi/thread/wait_word.hpp` | `SharedWaitWord`, `SharedWaitWordRef`: a word in shared memory that threads of any process sleep on |
| `mpcabi/thread/shared_mutex.hpp` | `SharedMutexWord`, `SharedMutexRef`, `SharedMutexGuard`: a mutex in shared memory that reports its owner's death |
| `mpcabi/thread/peer_wait.hpp` | `waitForDoorbellOrPeer()` |
| `mpcabi/thread/local_mutex.hpp` | `LocalMutex`, `LockGuard` |
| `mpcabi/thread/error.hpp` | `SharedSyncError` |
| `mpcabi/c_api.h`, `mpcabi/c_api/` | the [C API](c-api.md) |

## Public and `detail` names

The rpc and heap layers build on the os and thread layers, whose headers are public too. Headers in a `detail/`
directory and names in a `detail` namespace are internals that public templates and inline functions use: they are
installed, the API reference leaves them out, and [compatibility](compatibility.md#not-covered) does not cover them.

## Main types

| Type | Thread safety | Destructor |
|---|---|---|
| `rpc::Client` | every member function, `close()` included; not assignment or destruction | calls `close()`, which waits for the connection's threads, not for calls in progress |
| `rpc::Server` | `run()`, `requestStop()`, `stats()` | stops the server and waits for its threads, except on one of them |
| `rpc::CallbackGuard<T>` | one thread at a time | ends the registration and waits for the handler's calls on other threads |
| `heap::ServerHeap`, `heap::ClientHeap` | `malloc()`, `calloc()`, `free()`, `refresh()` and the queries, but nothing during a move or the destructor | unmaps the heap from this process; the owner's also removes its names on Linux |

## Callbacks

| Name | Side | Role |
|---|---|---|
| `CallbackStubSet<T, N>` | server | `N` stubs of the callback type `T` under its wire name; the largest `N` bound, at most `MPCABI_MAX_CALLBACK_SLOT_COUNT`, caps the registrations of `T` at once in the process |
| `CallbackStubs` | server | the stub sets of `ServerOptions::callbackStubs` |
| `CopyCString<I>` | server | in a stub set: the string of parameter `I` travels with the call, for up to `MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT` parameters |
| `Client::registerCallback<T>()`, `registerCallbackWithGuard<T>()` | client | binds a handler to a free stub and returns the stub; up to `MPCABI_MAX_CALLBACK_OBJECT_COUNT` registrations and `MPCABI_MAX_CALLBACK_TYPE_COUNT` types per `Client` |
| `CallbackGuard<T>` | client | ends its registration on `reset()` or destruction |
| `CallbackCall` | client | the handler's first argument: `copyCString()`, `copyBuffer()`, `resolve()`, `raw()` |
| `CallbackPolicy<T>` | both | the value that a failed call through a `noexcept` `T` returns ([errors](errors.md#policy-customization)) |
| `FailureValue<E>` | both | the value that a failed call gives the error type `E`, as the result and through `E*` parameters ([errors](errors.md#failurevalue)) |
| `ReleasedCallback` | server | a callback pointer that `onCallbackReleased` or `onDisconnect` reports, to forget everywhere |
| `TypeRegistration`, `UseTypes` | both | declare callback types and their wire names from the `init` hooks of `IpcTypeTraits` |

A wire name has fewer than `MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES` bytes ([callbacks](../guides/callbacks.md)).

## Building the API reference

Configure with `-DMPCABI_BUILD_DOCS=ON` ([CMake](cmake.md#cache-options)) and build the target `mpcabi_docs`: the
reference is then in `<build>/docs/api/html/index.html`.
