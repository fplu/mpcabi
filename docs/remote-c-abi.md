# Turning a local C ABI into a remote C ABI

The intended use of `mpcabi` is to keep a small C ABI at the application boundary while moving the implementation to another process.
The public C header stays plain C. The adapter layer is C++17 and uses `mpcabi::Rpc`, optional callback stubs, and the fixed-address heap when a payload must stay copy-free.

This page shows the minimal pattern with one realistic image-processing ABI. It covers:

- trivial values: copied directly through the RPC stack;
- copied buffers: copied into the stack and copied back on return;
- copy-free buffers: allocated from the fixed-address heap and passed as raw pointers;
- display callbacks: materialized as function pointers callable by the remote implementation.

## 1. Local C ABI

Start with a normal local C ABI. Nothing in this header exposes C++ or `mpcabi` types.

```c
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum edge_status {
    edge_status_ok = 0,
    edge_status_invalid_argument = 1,
    edge_status_not_initialized = 2,
    edge_status_remote_error = 3
} edge_status;

typedef struct edge_frame {
    uint8_t* rgba;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
} edge_frame;

typedef struct edge_label {
    char* text;
    uint32_t capacity;
} edge_label;

typedef void (*edge_display_callback)(const edge_frame* frame, void* user);

edge_status edge_init(const char* endpoint, const char* heap_name);
void edge_shutdown(void);

edge_status edge_frame_create(uint32_t width, uint32_t height, edge_frame* out_frame);
void edge_frame_destroy(edge_frame frame);

edge_status edge_score(int32_t sample, int32_t* out_score);
edge_status edge_make_label(edge_label label);
edge_status edge_display(edge_frame* frame, edge_display_callback callback, void* user);

#ifdef __cplusplus
}
#endif
```

`edge_score` is the trivial path. `edge_make_label` is the copied-buffer path. `edge_display` is the copy-free plus callback path. `edge_frame_create` and `edge_frame_destroy` make the copy-free contract explicit: frames returned by this ABI are backed by the shared heap, so their raw pointers are meaningful in both processes.

## 2. Remote signatures

The remote functions can be cleaner than the public C facade. Status codes and output pointers are kept at the local C boundary; the remote ABI uses return values and direct arguments.

```cpp
#include "edge.h"

#include <cstddef>
#include <cstdint>
#include <mpcabi/heap.hpp>
#include <mpcabi/rpc.hpp>

using EdgeScore = int32_t (*)(int32_t sample);
using EdgeMakeLabel = void (*)(edge_label label);
using EdgeDisplay = void (*)(edge_frame* frame, edge_display_callback callback, void* user);
```

The only custom transfer type here is `edge_label`. It is copied into the RPC stack and copied back after the remote call returns.

```cpp
namespace mpcabi
{
    template <>
    struct IpcTypeTraits<edge_label>
    {
        static constexpr TransferKind Kind = TransferKind::Custom;

        struct Adapter
        {
            static void writeArgument(CallWriter& writer, const edge_label& value)
            {
                const StackBlock block = writer.pushArray(value.text, static_cast<std::size_t>(value.capacity));
                writer.write(block.offset());
                writer.write(value.capacity);
                writer.copyBackOnReturn(value.text, block, static_cast<std::size_t>(value.capacity));
            }

            static edge_label readArgument(CallReader& reader)
            {
                const StackOffset offset = reader.read<StackOffset>();
                const uint32_t capacity = reader.read<uint32_t>();
                return edge_label{reader.pointer<char>(offset, static_cast<std::size_t>(capacity)), capacity};
            }
        };
    };
} // namespace mpcabi
```

No custom trait is needed for `edge_frame*`: it is a raw pointer. It is copy-free only when the object it points to was allocated from the shared heap opened by every participating process at the same fixed address.

## 3. Server process

The server owns the heap and binds the remote functions. The display callback is declared with `CallbackStubs` so a client can materialize a function pointer that is callable in this server process.

```cpp
namespace
{
    extern "C" int32_t remote_score(const int32_t sample) noexcept
    {
        return sample * 2;
    }

    extern "C" void remote_make_label(const edge_label label) noexcept
    {
        if ((label.text != nullptr) && (label.capacity >= 6U))
        {
            label.text[0] = 'e';
            label.text[1] = 'd';
            label.text[2] = 'g';
            label.text[3] = 'e';
            label.text[4] = '\0';
        }
    }

    extern "C" void remote_display(edge_frame* const frame, const edge_display_callback callback,
                                    void* const user) noexcept
    {
        if ((frame != nullptr) && (callback != nullptr))
        {
            callback(frame, user);
        }
    }
}

int run_server(const char* const endpoint, const char* const heapName)
{
    mpcabi::heap::ServerHeap heap{heapName, 64U * 1024U * 1024U, 1024U * 1024U, 64U};

    mpcabi::Rpc::FunctionCollection functions{mpcabi::UseTypes<edge_label>{}};
    functions.bind("score", &remote_score);
    functions.bind("make_label", &remote_make_label);
    functions.bind("display", &remote_display);

    mpcabi::CallbackStubs callbackStubs{mpcabi::CallbackStubSet<edge_display_callback, 8U>{"edge_display"}};
    mpcabi::Rpc::Server server{endpoint, functions, callbackStubs};
    server.run();
    return 0;
}
```

## 4. Client-side C facade

The facade hides C++ state and exposes the original C ABI. It opens the server-owned heap, connects to the RPC endpoint, resolves remote functions once, and keeps callback guards scoped to each call.

```cpp
namespace
{
    struct EdgeState final
    {
        std::unique_ptr<mpcabi::heap::ClientHeap> heap{};
        std::unique_ptr<mpcabi::Rpc::Remote> remote{};
        EdgeScore score = nullptr;
        EdgeMakeLabel makeLabel = nullptr;
        EdgeDisplay display = nullptr;
    };

    EdgeState gEdge{};

    bool ready() noexcept
    {
        return (gEdge.heap != nullptr) && (gEdge.remote != nullptr) && (gEdge.score != nullptr) &&
               (gEdge.makeLabel != nullptr) && (gEdge.display != nullptr);
    }
} // namespace

extern "C" edge_status edge_init(const char* const endpoint, const char* const heapName) noexcept
{
    if ((endpoint == nullptr) || (heapName == nullptr))
    {
        return edge_status_invalid_argument;
    }
    try
    {
        auto heap = std::make_unique<mpcabi::heap::ClientHeap>(heapName);
        auto remote = std::make_unique<mpcabi::Rpc::Remote>(
            mpcabi::Rpc::connect(endpoint, mpcabi::UseTypes<edge_label>{}));
        gEdge.score = remote->get<EdgeScore>("score");
        gEdge.makeLabel = remote->get<EdgeMakeLabel>("make_label");
        gEdge.display = remote->get<EdgeDisplay>("display");
        gEdge.heap = std::move(heap);
        gEdge.remote = std::move(remote);
        return edge_status_ok;
    }
    catch (...)
    {
        gEdge = EdgeState{};
        return edge_status_remote_error;
    }
}

extern "C" void edge_shutdown(void)
{
    gEdge = EdgeState{};
}

extern "C" edge_status edge_frame_create(const uint32_t width, const uint32_t height, edge_frame* const outFrame)
{
    if ((outFrame == nullptr) || (width == 0U) || (height == 0U) || (!ready()))
    {
        return edge_status_invalid_argument;
    }
    const uint32_t stride = width * 4U;
    uint8_t* const rgba = static_cast<uint8_t*>(gEdge.heap->calloc(static_cast<std::size_t>(height), stride));
    if (rgba == nullptr)
    {
        return edge_status_remote_error;
    }
    *outFrame = edge_frame{rgba, width, height, stride};
    return edge_status_ok;
}

extern "C" void edge_frame_destroy(const edge_frame frame)
{
    if (ready())
    {
        gEdge.heap->free(frame.rgba);
    }
}

extern "C" edge_status edge_score(const int32_t sample, int32_t* const outScore) noexcept
{
    if ((outScore == nullptr) || (!ready()))
    {
        return edge_status_invalid_argument;
    }
    try
    {
        *outScore = gEdge.score(sample);
        return edge_status_ok;
    }
    catch (...)
    {
        *outScore = 0;
        return edge_status_remote_error;
    }
}

extern "C" edge_status edge_make_label(const edge_label label) noexcept
{
    if (((label.text == nullptr) && (label.capacity != 0U)) || (!ready()))
    {
        return edge_status_invalid_argument;
    }
    try
    {
        gEdge.makeLabel(label);
        return edge_status_ok;
    }
    catch (...)
    {
        return edge_status_remote_error;
    }
}

extern "C" edge_status edge_display(edge_frame* const frame, const edge_display_callback callback,
                                    void* const user) noexcept
{
    if ((frame == nullptr) || (callback == nullptr) || (!ready()))
    {
        return edge_status_invalid_argument;
    }
    try
    {
        auto guard = gEdge.remote->registerCallbackWithGuard<edge_display_callback>(
            "edge_display", [callback](mpcabi::CallbackCall& call, const edge_frame* remoteFrame,
                                        void* callbackUser) noexcept
            {
                static_cast<void>(call);
                callback(remoteFrame, callbackUser);
            });
        gEdge.display(frame, guard.get(), user);
        return edge_status_ok;
    }
    catch (...)
    {
        return edge_status_remote_error;
    }
}
```

## Rules to keep the ABI clean

The public C ABI should remain status-code based and should not expose exceptions, C++ object lifetimes, or `mpcabi` headers. The C++ facade owns the remote connection, heap handle, and callback guards.

Trivial parameters and return values use the default `TransferKind::Value`. Copied buffers use a small `TransferKind::Custom` adapter that writes bytes into the stack and requests copy-back when the public ABI expects mutation. Copy-free data must be allocated from the shared heap and must be freed through the same facade.

Function pointers registered with `FunctionCollection::bind` and callback stubs use the C++ object representation of the function pointer under the library's ABI contract. The bytes are decoded only in the process that registered or materialized the pointer. They are not persistent identifiers and must not be reused across unrelated processes, builds, architectures, or library versions.
