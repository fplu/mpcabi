# Callback handling

Callbacks are materialized in the process that will call them.

A server declares the callback signatures for which it can allocate local function-pointer stubs:

```cpp
using OnText = int (*)(const char* text);

mpcabi::CallbackStubs callbackStubs{
    mpcabi::CallbackStubSet<OnText, 16U>{"OnText"}
};

Rpc::Server server{endpoint, functions, callbackStubs};
```

The callback-owning client registers a callable and asks the connected server to materialize a pointer for it:

```cpp
auto guard = remote.registerCallbackWithGuard<OnText>(
    "OnText", [](mpcabi::CallbackCall& call, const char* text) noexcept {
        text = call.resolveNullTerminated(text);
        std::puts(text);
        return 0;
    });

OnText serverPointer = guard.get();
```

`serverPointer` is a function-pointer value meaningful in the connected server process. It must not be called in the client process and must not be reused with a different remote process. Function-pointer arguments are encoded as callback descriptors; they are not copied as raw process-local addresses. Passing an unregistered function pointer fails.

Callback type names are part of the wire ABI. Every process that registers, exports, or materializes the same callback signature must use the same explicit name string, such as `"OnText"` above. The no-name `TypeRegistry::registerCallbackType<T>()` and `registerCallbackSlot<T>(callback)` overloads use compiler-provided function spelling and are retained only for same-build local compatibility; they are not stable across compilers, compiler versions, or toolchains.

`registerCallbackWithGuard` is the RAII form. Destroying the guard releases one ownership reference. `registerCallback` is the unguarded form; release it with `remote.unregisterCallback(pointer)`.

When the same lvalue callable object is registered more than once for the same callback type on the same `Remote`, the runtime reuses the existing materialized server stub instead of consuming a new slot. The registration stores the callable object's address as an identity key and keeps an atomic ownership count. The server-side slot and client-side callable object are released only when the final guard/reset or `unregisterCallback(pointer)` drops that count to zero. Temporary/rvalue callable registrations do not participate in this address-based reuse.

`CallbackStubSet<T, Count>` defines the maximum number of simultaneously materialized callback pointers for that signature in one process. The count is not global and not per-thread. Exhaustion is a deterministic callback error.

## Local/remote function-pointer pairs

For non-capturing C function pointers, register an explicit local/remote pair. The local function remains callable in the owning process; the runtime uses the pair to serialize that local pointer as the already-materialized peer callback pointer.

```cpp
int isServerLocalText(const char* text) noexcept;

auto guard = remote.registerCallbackWithGuard(
    "OnText",
    &isServerLocalText,
    [](mpcabi::CallbackCall& call, const char* text) noexcept -> int {
        return isServerLocalText(call.resolveNullTerminated(text));
    });

auto emitText = remote.getManual<EmitText>(
    "emit_text",
    [](mpcabi::ManualCall<int>& call, OnText callback) {
        return call.invoke(call.resolveCallback(callback));
    });

const int result = emitText(&isServerLocalText);
```

`ManualCall::resolveCallback` is the explicit user-code conversion point for manual stack encoding. `ManualCall::tryResolveCallback` and `CallWriter::tryResolveCallback` are the non-throwing forms. The typed `Remote::get<T>()` wrapper uses the same `writeArgument` path internally, so it also requires the pointer to be registered before serialization.

## Pointer arguments

The callback owner interprets callback arguments. `CallbackCall` exposes helpers to decide how pointer values should be used:

- `pointerInfo(pointer)` returns known pointer metadata.
- `isRemoteCopyAvailable(pointer)` reports whether the callback-calling side attached a copy for that pointer.
- `tryResolveNullTerminated(pointer)` is the non-throwing form; `resolveNullTerminated(pointer)` throws on invalid stack metadata.
- `tryResolveBuffer(pointer, bytes, view)` is the non-throwing form; `resolveBuffer(pointer, bytes)` resolves an attached copy when present and otherwise intentionally falls back to the raw pointer value. **Warning:** that fallback is safe only when the pointer is already known to address memory valid in the callback process (for example, a fixed-address shared-heap allocation or same-process callback). It does not validate arbitrary peer-supplied pointers. Use the `copy*FromRemote` helpers when an attached copy is required.
- `tryCopyNullTerminatedFromRemote(pointer, out)` and `tryCopyBufferFromRemote(pointer, bytes, view)` are the non-throwing forms for remote-copy-only access.
- `copyNullTerminatedFromRemote(pointer)` and `copyBufferFromRemote(pointer, bytes)` require an attached remote copy.

For C string callback arguments, the materialized server stub attaches a null-terminated copy to the callback invocation stack. The owner receives the original pointer value and can explicitly resolve it. The copied storage is scoped to that callback invocation and is automatically freed when the invocation returns.

Shared-heap pointers remain raw pointers. If both processes mapped the heap at the fixed address, the callback owner can keep the pointer as-is and can validate it with the relevant heap handle.

## Exception boundary

Generated callback stubs and stored callback handlers catch all exceptions. No exception is allowed to cross a C ABI callback boundary. On failure, the runtime records the last error and returns the callback policy fallback value for non-void signatures.
