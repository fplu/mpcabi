# Vector math example

This example is the main architecture demo for `mpcabi`. It models a small 2D `uint32_t` vector-file API in two interchangeable configurations:

- **local**: `client.cpp` links against `vector_math_local.cpp` and calls an in-process engine;
- **remote**: the same `client.cpp` links against `vector_math_remote.cpp`, connects to `server.cpp`, and uses `mpcabi` for typed RPC, stack payloads, shared-heap ranges, and callback conversion.

The client includes only one public header:

```cpp
#include "vector_math.hpp"
```

The call sites are intentionally identical in both modes. The main semantic difference is initialization: remote initialization binds the endpoint, maps the shared heap, obtains remote function pointers, and registers callback local/remote pairs. After `vector_math::initialize(config)`, calls such as `get_at`, `load_range`, `write_at`, and `visit_ranges_until` look the same as local calls. In remote mode, callbacks passed to `visit_ranges_until()` and `find_first()` must be the callbacks registered in `ClientConfig`; passing another function pointer is rejected before dispatch.

Normal client teardown uses `vector_math::shutdown()`. In remote mode this only releases the client connection, callback registrations, and heap mapping. The separate `vector_math::request_server_shutdown()` helper exists so this self-contained demo and the tests can stop the remote server process explicitly.

## API cases covered

| API | Transfer case |
|---|---|
| `VectorFile open_vector(const char* path)` | Path string is pushed to the RPC stack in remote mode. |
| `std::uint32_t get_at(VectorFile file, std::size_t index)` | Opaque handle plus scalar arguments. |
| `const std::uint32_t* load_range(...)` / `free_range(...)` | Returned data is API-owned; remote mode returns shared-heap memory. |
| `std::uint64_t sum_buffer(const std::uint32_t* values, std::size_t count)` | Input buffer is pushed to the RPC stack. |
| `void write_at(...)` | Client buffer is pushed to the RPC stack before the remote write. |
| `std::size_t copy_range_to_buffer(...)` | Output buffer uses stack copy-back. |
| `visit_ranges_until(...)` and `find_first(...)` | Callback function pointers are converted through registered local/remote pairs. |
| `VectorMetadata get_metadata(...)` | Trivially copyable struct return. |
| `compare_ranges(...)` | Multiple opaque handles in one call. |

## Running it

Local mode:

```bash
./build/dev/examples/vector_math/mpcabi_vector_math_local_example
```

Remote mode, terminal 1:

```bash
./build/dev/examples/vector_math/mpcabi_vector_math_remote_server demo.endpoint demo.heap
```

Remote mode, terminal 2:

```bash
./build/dev/examples/vector_math/mpcabi_vector_math_remote_client_example demo.endpoint demo.heap
```

Both clients print `vector math scenario passed` when the scenario succeeds. The remote client requests demo-server shutdown before it exits.
