# Manual stack calls

`Remote::get<T>()` is the high-level path: each argument is serialized through `IpcTypeTraits<T>`.

## Plain function-pointer bindings

`Remote::get<TFunction, TSlot>()` returns a C-style function pointer by binding a process-global static trampoline for the pair `(TFunction, TSlot)`. This is intentional so the result can be passed through APIs that require an actual function pointer. The trade-off is that two simultaneously live bindings with the same function signature and the same slot overwrite each other. Use a distinct `TSlot` for each live binding of the same signature, or prefer `getManual()` / a generated facade when ownership of several remotes must be explicit.

The lower-level path is `Remote::getManual<T>()`. It returns a callable object whose public signature is `T`, but each call is routed through an encoder callback:

```cpp
using Print = int (*)(const char* text);

auto print = remote.getManual<Print>("print_from_stack",
    [](mpcabi::ManualCall<int>& call, const char* const text) {
        const mpcabi::RemoteStackAddress<char> remoteText = call.push(text, std::strlen(text) + 1U);
        return call.invoke(remoteText);
    });
```

The encoder receives the public call arguments plus a `ManualCall<Return>` handle. The handle can push transient data to the outgoing stack and returns a `RemoteStackAddress<T>`. That address is serialized as a value argument. On the receiving side, a low-level implementation can turn it into a process-local pointer while the function or callback is being dispatched:

```cpp
extern "C" int print_from_stack(mpcabi::RemoteStackAddress<char> text)
{
    std::puts(mpcabi::currentStackPointer(text));
    return 0;
}
```

`ManualCall` exposes these stack push helpers:

```cpp
call.push(value);              // one trivially-copyable value
call.push(pointer, count);     // contiguous array
call.pushContainer(container); // data() + size()
call.pushRange(first, last);   // iterator range
```

`call.invoke(args...)` serializes the explicit wire arguments, performs the remote call, then restores the local outgoing stack cursor even if the call fails. This is the public substrate used by custom traits and generated ABI facades when they need control over the wire shape without exposing that complexity at the normal callsite.

The same pattern is compiled inside `examples/vector_math`, notably for `open_vector`, `sum_buffer`, `write_at`, and `copy_range_to_buffer`.
