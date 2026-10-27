# C API

## Core set

A C program that shares a heap with another process needs these; the
[shared heap guide](../guides/shared-heap.md#use-it-from-c) shows them in code.

| Function | Does |
|---|---|
| `mpcabi_heap_create()` | creates a heap and makes this process its owner |
| `mpcabi_heap_open()` | maps a heap that another process created, at the same address |
| `mpcabi_heap_malloc()`, `mpcabi_heap_free()` | allocate a block, and free it from any process |
| `mpcabi_heap_close()` | unmaps the heap from this process |
| `mpcabi_last_error_message()` | says why the last failed call of this thread failed |
| `mpcabi_version()` | gives the version of the library that the program loaded |

Every process that maps a heap can write all of it: mpcabi checks its own data in the heap, never the blocks
([trust model](../../SECURITY.md#trust-model)). Calls between processes need C++, which a C facade wraps for C programs
([shared libraries](../guides/shared-libraries.md#build-a-c-facade-and-load-it-from-c-and-ctypes)). The
[API reference](https://fplu.github.io/mpcabi/) documents each function.

## Functions by header

| Header | Family | Declares |
|---|---|---|
| `mpcabi/c_api.h` | all | the four headers below |
| `mpcabi/c_api/status.h` | statuses | `mpcabi_status`, `mpcabi_last_error_code()`, `mpcabi_last_error_message()`, `mpcabi_last_error_clear()`, `mpcabi_status_string()` |
| `mpcabi/c_api/library.h` | version and limits | `mpcabi_version()`, `mpcabi_version_string()`, `mpcabi_protocol_version()`, `mpcabi_max_object_name_length()` |
| `mpcabi/c_api/heap.h` | options | `mpcabi_heap_handle`, `mpcabi_heap_options`, `mpcabi_heap_options_init()` |
| | create, open, close | `mpcabi_heap_create()`, `mpcabi_heap_open()`, `mpcabi_heap_close()` |
| | allocation | `mpcabi_heap_alloc()`, `mpcabi_heap_alloc_zeroed()`, `mpcabi_heap_malloc()`, `mpcabi_heap_calloc()`, `mpcabi_heap_free()`, `mpcabi_heap_refresh()` |
| | queries | `mpcabi_heap_contains()`, `mpcabi_heap_is_owner()`, `mpcabi_heap_base_address()`, `mpcabi_heap_reserved_bytes()`, `mpcabi_heap_segment_bytes()`, `mpcabi_heap_segment_count()`, `mpcabi_heap_segment_capacity()`, `mpcabi_heap_max_allocation_bytes()` |
| | limits | `mpcabi_heap_max_name_length()`, `mpcabi_heap_max_segment_count()`, `mpcabi_heap_min_segment_bytes()`, `mpcabi_heap_max_segment_bytes()`, `mpcabi_heap_page_size()`, `mpcabi_heap_base_alignment()`, `mpcabi_heap_alignment()`, `mpcabi_heap_max_open_heaps()`, `mpcabi_heap_layout_version()` |
| `mpcabi/c_api/export.h` | macros | `MPCABI_CALL`, `MPCABI_NOEXCEPT` |

## Statuses and the last error

The functions follow the [error contract](errors.md#error-contract), and `mpcabi_status_string()` names a status. The
functions of `library.h`, the heap limits and the status functions cannot fail.

`mpcabi_heap_malloc()` and `mpcabi_heap_calloc()` return NULL on failure, as `malloc()` and `calloc()` do, for code
written around those. `mpcabi_heap_alloc()` and `mpcabi_heap_alloc_zeroed()` return the status, as every other heap
function that can fail does, and store the pointer: prefer them where you branch on the status.

## Thread safety and handle ownership

A handle from `mpcabi_heap_create()` or `mpcabi_heap_open()` belongs to the caller until `mpcabi_heap_close()`, which
frees it and unmaps the heap from this process, so pointers into the heap become invalid there. Several threads may use
one handle at once, but no call on it may overlap `mpcabi_heap_close()` or follow it.

A block may be freed through any handle on its heap, in any process. Closing the owner's handle ends the heap for the
processes that have not mapped it: on Linux the owner removes every name, so later opens fail and an opener cannot map a
segment that it had not mapped yet; on Windows each object lasts while some process holds it. Call
`mpcabi_heap_refresh()` in an opener before the owner closes to keep every segment there.

## Use from C99

`<mpcabi/c_api.h>` compiles as C99 without extensions, and as C++. Fill an `mpcabi_heap_options` with
`mpcabi_heap_options_init(&options, sizeof options)` before you change fields: the library reads `struct_size` bytes of
it. A project in C alone links `mpcabi::heap`, as the
[CMake guide](../guides/cmake-integration.md#use-find_package) says.

## Export and calling-convention macros

| Macro | Header | Value |
|---|---|---|
| `MPCABI_API` | `mpcabi/export.h`, generated | empty in a static mpcabi; in a shared one, `__declspec(dllexport)` while mpcabi builds and `__declspec(dllimport)` elsewhere on Windows, `__attribute__((visibility("default")))` on Linux |
| `MPCABI_SHARED` | `mpcabi/export.h`, generated | 1 in a shared mpcabi, 0 in a static one |
| `MPCABI_CALL` | `mpcabi/c_api/export.h` | the calling convention of each C function, empty on the 64-bit targets that mpcabi builds for |
| `MPCABI_NOEXCEPT` | `mpcabi/c_api/export.h` | `noexcept` in C++, empty in C; no C function throws |

## Library version

`mpcabi_version()` returns the `MPCABI_VERSION_NUMBER`, `(major << 16) | (minor << 8) | patch`, of the headers that the
library was built with, `mpcabi_version_string()` their `MPCABI_VERSION_STRING`, and `mpcabi_protocol_version()` the
wire protocol version. `<mpcabi/c_api.h>` includes `<mpcabi/version.hpp>`, which compiles as C: its C++ part is under
`#ifdef __cplusplus`. A program that loads mpcabi at run time compares the major and minor versions
([compatibility](compatibility.md#version-numbers)):

<!-- snippet: tests/docs/c_api.c#version-check -->
```c
// A patch release keeps the API and the ABI; a minor release may change both.
if ((mpcabi_version() >> 8) != (MPCABI_VERSION_NUMBER >> 8))
{
    fprintf(stderr, "mpcabi library %s does not match headers %s\n", mpcabi_version_string(),
            MPCABI_VERSION_STRING);
    return 1;
}
```

## Linking

The library is `libmpcabi.a`, or `libmpcabi.so` with the soname `libmpcabi.so.0.1`, on Linux, and `mpcabi.lib`, or
`mpcabi.dll` with its import library `mpcabi.lib`, on Windows; Debug builds add `d` before the extension. A shared
mpcabi exports the C functions above. Link it through its CMake targets or, on Linux, `pkg-config --cflags --libs
mpcabi` ([CMake](cmake.md#package-variables-and-compatibility)).
