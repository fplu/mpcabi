# How to use mpcabi from shared libraries and C facades

The code comes from the [C facade example](../../examples/c_facade), whose server receives the arguments as the facade
passes them ([trust model](../../SECURITY.md#trust-model)).

## Build with `BUILD_SHARED_LIBS`

Configure mpcabi with `-DBUILD_SHARED_LIBS=ON` ([CMake](../reference/cmake.md#cache-options)): the library becomes
`mpcabi.dll` or `libmpcabi.so` ([file names](../reference/c-api.md#linking)). On Windows, a program finds the DLL in its
own directory or on `PATH`, and the install puts it in `bin`.

## Mark exports

Export the functions of your library and hide everything else, as the facade does
([CMakeLists.txt](../../examples/c_facade/CMakeLists.txt)):

<!-- snippet: examples/c_facade/CMakeLists.txt#exports -->
```cmake
add_library(mpcabi_c_facade SHARED facade.cpp)
target_include_directories(mpcabi_c_facade PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mpcabi_c_facade PRIVATE mpcabi::rpc)
# Only the facade_* functions leave the library, also when it holds a static mpcabi.
set_target_properties(
    mpcabi_c_facade
    PROPERTIES DEFINE_SYMBOL MPCABI_FACADE_BUILDING CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
```

<!-- snippet: examples/c_facade/facade.h#export-macro -->
```c
#if defined(_WIN32)
#if defined(MPCABI_FACADE_BUILDING)
#define MPCABI_FACADE_API __declspec(dllexport)
#else
#define MPCABI_FACADE_API __declspec(dllimport)
#endif
#else
#define MPCABI_FACADE_API __attribute__((visibility("default")))
#endif
```

`DEFINE_SYMBOL` defines `MPCABI_FACADE_BUILDING` only while the library builds, so its callers import what it exports. A
static mpcabi is compiled with hidden symbols, so it stays inside the library that links it.

## Keep one mpcabi per process

Link mpcabi into one module of the process: a shared mpcabi that the executable and every library use, or a static one
in the only library that calls mpcabi, such as the facade. A second copy keeps state of its own
([damage](../how-to-corrupt.md#mixing-builds)). With one shared mpcabi, handlers, function pointers and stub
sets compiled into a library share the threads and the last error of the executable: a call that a library's handler
makes nests in the call that waits for it ([tests/shared_library](../../tests/shared_library)).

## Build a C facade and load it from C and ctypes

Give each facade function a C signature and a status result, and let no exception out
([facade.cpp](../../examples/c_facade/facade.cpp)):

<!-- snippet: examples/c_facade/facade.cpp#run -->
```cpp
/// Runs `call` on `handle`: returns 0 and clears the error, or keeps the text of what `call` threw and returns
/// its status. No exception leaves.
template <typename TCall>
int run(facade_handle* const handle, const TCall& call) noexcept
{
    if (handle == nullptr)
    {
        return static_cast<int>(mpcabi::LastErrorCode::InvalidArgument);
    }
    try
    {
        call();
        handle->error[0] = '\0';
        return 0;
    }
    catch (const rpc::RpcError& error)
    {
        return fail(handle, error.code(), error.what());
    }
    catch (...)
    {
        return fail(handle, mpcabi::LastErrorCode::RuntimeError, "unknown exception");
    }
}
```

A C program links the library, or loads it at run time ([loader.c](../../examples/c_facade/loader.c)):

<!-- snippet: examples/c_facade/loader.c#load -->
```c
#if defined(_WIN32)
    /* Its dependencies come from its own directory and the system ones, as with Python's ctypes. */
    library = LoadLibraryExA(argv[1], NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (library == NULL)
    {
        fprintf(stderr, "LoadLibraryExA failed with error %lu\n", GetLastError());
        return EXIT_FAILURE;
    }
#else
    library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (library == NULL)
    {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return EXIT_FAILURE;
    }
#endif
```

Python loads it with ctypes ([facade.py](../../examples/c_facade/facade.py)):

<!-- snippet: examples/c_facade/facade.py#load-facade -->
```python
def load_facade(path):
    """Loads the facade and declares the types of every function: without them, ctypes passes and returns C ints,
    which cut 64-bit pointers."""
    facade = ctypes.CDLL(path)
    facade.facade_open.argtypes = [ctypes.c_char_p, ctypes.POINTER(HandlePointer)]
    facade.facade_open.restype = ctypes.c_int
    facade.facade_add.argtypes = [HandlePointer, ctypes.c_int32, ctypes.c_int32, ctypes.POINTER(ctypes.c_int64)]
    facade.facade_add.restype = ctypes.c_int
    facade.facade_count.argtypes = [HandlePointer, ctypes.c_int32, OnValue, ctypes.c_void_p]
    facade.facade_count.restype = ctypes.c_int
    facade.facade_error.argtypes = [HandlePointer]
    facade.facade_error.restype = ctypes.c_char_p
    facade.facade_close.argtypes = [HandlePointer]
    facade.facade_close.restype = None
    return facade
```

Run the script with Python 3.8 or later, `python3 facade.py <library> <endpoint>`: it needs only the standard library
([commands](../../examples/c_facade/README.md#build-and-run)). The test `mpcabi_c_facade_python_tests` runs it through
uv, with CPython 3.12, when configure finds uv, which `MPCABI_UV_EXECUTABLE` names.

## Unload in order

Close the library's handles before you unload it ([shutdown](shutdown.md#prepare-a-module-for-unloading)).
