# mpcabi

`mpcabi` is a C++17 shared-memory RPC bridge for building remote implementations of C-ABI-shaped APIs. It lets a client call ordinary typed function pointers while the implementation runs in another process.

Use it when you want to keep a small C-style API boundary—opaque handles, scalar values, raw buffers, callbacks, and plain structs—but move the backing implementation into a separate process for isolation, supervision, or process-local resource ownership.

Payloads have two transfer paths:

- values and short-lived buffers are copied through a bounded per-call RPC stack, with optional copy-back for output buffers;
- large or long-lived payloads can remain copy-free when allocated from a fixed-address shared heap mapped by every participating process.

The main public C++ entrypoints are:

- `<mpcabi/rpc.hpp>` for typed function-pointer RPC, callbacks, custom traits, and manual stack calls;
- `<mpcabi/heap.hpp>` for fixed-address shared heap ownership and raw-pointer payloads;
- `<mpcabi.hpp>` as a convenience umbrella.

The stable C headers are `<mpcabi/heap/c_api.h>` and `<mpcabi/c_api/error.h>`.

## When to use it

`mpcabi` is useful when the public API shape should stay close to a C ABI while the implementation lives out of process. Typical examples include plugin isolation, service supervision, native library sandboxing, process-local device or GPU ownership, and APIs that must expose simple function pointers instead of generated stubs.

Do not treat it as a general network RPC stack. It is a local interprocess transport built around shared memory, process-shared synchronization, fixed-address heap mapping, and C++17 adapter code.

## Capability matrix

| Capability | How `mpcabi` supports it | Example |
|---|---|---|
| Scalar calls | Typed remote function pointers | `add(int, int)` |
| Opaque handles | Handle traits / raw pointer representation | `VectorFile` |
| Struct returns | Trivially copyable values | `VectorMetadata` |
| Input buffers | Manual stack push or custom `IpcTypeTraits` | `sum_buffer`, `write_at` |
| Output buffers | Stack copy-back on return | `copy_range_to_buffer` |
| Copy-free payloads | Fixed-address shared heap | `load_range` |
| Callbacks | Materialized callback stubs | `visit_ranges_until`, `find_first` |
| Same public API, local or remote | One header, two implementations | `examples/vector_math` |

## Minimal typed RPC

Server process:

```cpp
#include <mpcabi/rpc.hpp>

#include <atomic>
#include <chrono>
#include <thread>

namespace
{
    using Rpc = mpcabi::Rpc;

    std::atomic<bool> stopRequested{false};

    extern "C" int add(int left, int right) noexcept
    {
        return left + right;
    }

    extern "C" void shutdown() noexcept
    {
        stopRequested.store(true, std::memory_order_release);
    }
}

int main()
{
    Rpc::FunctionCollection functions{};
    functions.bind("add", &add);
    functions.bind("shutdown", &shutdown);

    Rpc::Server server{"demo.endpoint", functions};
    while (!stopRequested.load(std::memory_order_acquire))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    server.requestStop();
}
```

Client process:

```cpp
#include <mpcabi/rpc.hpp>

using Add = int (*)(int, int);
using Shutdown = void (*)(void);

int main()
{
    mpcabi::Rpc::Remote remote = mpcabi::Rpc::connect("demo.endpoint", mpcabi::UseTypes<>{});
    Add add = remote.get<Add>("add");
    Shutdown shutdown = remote.get<Shutdown>("shutdown");

    const int answer = add(40, 2);
    shutdown();
    return (answer == 42) ? 0 : 1;
}
```

This shows the API shape only. The compiled [`examples/readme`](examples/readme) target contains a working multiprocess variant with setup/teardown code.

## C-ABI facade pattern

The recommended larger pattern is:

1. keep one public API header with C-like types and function declarations;
2. provide an in-process implementation for local use and tests;
3. provide a remote implementation that connects to an `mpcabi::Rpc::Server`, resolves function pointers, registers callback stubs, and optionally opens a shared heap;
4. compile the same client code against either implementation.

[`examples/vector_math`](examples/vector_math) demonstrates this pattern. The same `client.cpp` source calls the same `vector_math.hpp` API in local and remote modes. The remote implementation adapts path strings and short buffers through manual stack calls, returns large ranges through the shared heap, converts callbacks through registered stubs, and preserves opaque-handle and struct-return call sites.

## Payload model

`mpcabi` deliberately separates copied and copy-free payloads.

Copied payloads use the per-call RPC stack. Trivially copyable values work directly. Larger or structured payloads can be pushed manually with `mpcabi::ManualCall` or encoded through custom `IpcTypeTraits`. Output buffers can be registered for copy-back so the caller sees remote writes after the call returns.

Copy-free payloads use `mpcabi::heap::ServerHeap` and `mpcabi::heap::ClientHeap`. Raw pointers are meaningful in multiple processes only when they point into a shared heap that each process maps at the same fixed virtual address. If fixed-address mapping is unavailable, the application must fail initialization or choose a copied fallback signature.

## Libraries

- `mpcabi::os`: shared memory, events, virtual memory, and OS errors;
- `mpcabi::thread`: thread context and process-shared synchronization;
- `mpcabi::rpc`: header-only typed RPC;
- `mpcabi::heap`: fixed-address shared heap and C API.

## CMake

Installed package:

```cmake
find_package(mpcabi CONFIG REQUIRED)
target_link_libraries(my_target PRIVATE mpcabi::rpc mpcabi::heap)
```

Vendored copy:

```cmake
set(MPCABI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(MPCABI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(MPCABI_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(path/to/mpcabi)
target_link_libraries(my_target PRIVATE mpcabi::rpc mpcabi::heap)
```

When `mpcabi` is configured as the top-level project, tests, examples, and install rules are enabled by default. When it is included through `add_subdirectory`, they default to off.

## Build and test

Linux, using the default `userfaultfd` fault backend:

```bash
cmake -S . -B build/linux -DCMAKE_BUILD_TYPE=Debug -DMPCABI_FORCE_GTEST_SHIM=ON
cmake --build build/linux -j
ctest --test-dir build/linux --output-on-failure
```

For the Linux POSIX-signal fallback backend, configure with `-DMPCABI_LINUX_FAULT_BACKEND=signal`.

Windows (Developer PowerShell for Visual Studio 2022):

```powershell
cmake -S . -B build/windows -G "Visual Studio 17 2022" -A x64 -DMPCABI_FORCE_GTEST_SHIM=ON
cmake --build build/windows --config Debug --parallel
ctest --test-dir build/windows -C Debug --output-on-failure --timeout 180
```

For the publication gate (Debug + Release + repeated Release tests + install + external `find_package` consumer):

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\run-windows-full-tests.ps1 -SourceDir . -StressRuns 100 -CTestTimeoutSeconds 180
```

Quality targets:

```bash
cmake --build <build-dir> --target format
cmake --build <build-dir> --target check-format
cmake --build <build-dir> --target check-tidy
```

## Examples

Compiled examples are intentionally split into two categories:

- [`examples/readme`](examples/readme): small working code that mirrors the README-level API;
- [`examples/vector_math`](examples/vector_math): a tiny 2D `uint32_t` vector-file API built twice, once as an in-process local library and once as an RPC-backed remote library.

The vector-math example demonstrates the intended architecture for larger C-like APIs:

- client business logic is compiled from the same `client.cpp` source in both modes;
- both modes include the same public header, `examples/vector_math/vector_math.hpp`;
- local mode links `vector_math_local.cpp`, while remote mode links `vector_math_remote.cpp`;
- the public API is identical after initialization: opaque `VectorFile` handles, scalar calls, shared-heap ranges, stack-pushed input buffers, copy-back output buffers, callback visitors, predicates, and struct returns;
- remote-only work is isolated in initialization, callback registration, and the remote binding implementation;
- the tests run the local and remote clients against the same scenario so behavior stays aligned.

Run the local example:

```bash
./build/linux/examples/vector_math/mpcabi_vector_math_local_example
```

Run the remote example in two terminals:

```bash
./build/linux/examples/vector_math/mpcabi_vector_math_remote_server demo.endpoint demo.heap
```

```bash
./build/linux/examples/vector_math/mpcabi_vector_math_remote_client_example demo.endpoint demo.heap
```

The remote client explicitly requests demo-server shutdown after the scenario. Normal client teardown only releases the client-side connection and heap mapping.

## Limitations and non-goals

- `mpcabi` is for local interprocess RPC, not network RPC.
- Raw pointers are portable across processes only when they point into the fixed-address shared heap.
- Fixed-address mapping can fail; callers must handle that at initialization time.
- Server-owned transport objects are tied to server lifetime.
- Established calls are blocking; connection/setup timeouts do not make every in-flight call cancellable.
- POSIX robust-mutex owner-death recovery is not currently provided.
- The C ABI surface is the heap/error API. The typed RPC API is C++17.

See the [documentation index](docs/README.md) for transport, callbacks, heap behavior, and platform details. The
[synchronization model](docs/synchronization.md) is normative for listener/session state transitions, channel closure,
lock ownership, and shutdown behavior.

## License

MIT.
