# C facade example

[facade.h](facade.h), a C API over `mpcabi::rpc::Client` in the shared library `mpcabi_c_facade`, a server for it, and
three callers.

## What it shows

- [facade.cpp](facade.cpp): each function returns 0 or the `mpcabi_status` of the failure, keeps its text for
  `facade_error()`, and lets no exception out. `facade_count()` registers the caller's callback for that call only.
- [CMakeLists.txt](CMakeLists.txt): only the `facade_*` functions leave the library, whether it holds mpcabi as a static
  or a shared library.
- [client.c](client.c) links the library; [loader.c](loader.c) loads it, closes its handle, then unloads it;
  [facade.py](facade.py) calls it through ctypes. The C programs build as C99.
- [server.cpp](server.cpp) serves `add` and `count` until its first client disconnects.

The server gets the arguments as the facade wrote them ([trust model](../../SECURITY.md#trust-model)).

## Build and run

With mpcabi built into `build/start` as in [getting started](../../docs/getting-started.md#set-up), start the
server from the root of the sources with an endpoint name, which it requires, unlike the other example servers:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_c_facade_server mpcabi.c_facade
```

Run the C client in another terminal with the same name. It prints `2 + 3 = 5, 1 + 2 + 3 = 6`, and the server exits
once the client disconnected:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_c_facade_client mpcabi.c_facade
```

Start the server again before each other caller. The loader takes the full path of the library, on Linux
`build/start/examples/c_facade/libmpcabi_c_facade.so`, and prints `2 + 3 = 5`:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_c_facade_loader "$PWD/build/start/examples/c_facade/libmpcabi_c_facade.so" mpcabi.c_facade
```

facade.py prints `2 + 3 = 5, counted [1, 2, 3]`:

<!-- run: ci -->
```shell
python3 examples/c_facade/facade.py build/start/examples/c_facade/libmpcabi_c_facade.so mpcabi.c_facade
```

On Windows, the library is `build\start\bin\mpcabi_c_facade.dll`.

The tests `mpcabi_c_facade_client_tests`, `mpcabi_c_facade_loader_tests` and `mpcabi_c_facade_python_tests` run each
caller against a server of its own.

## Read next

[How to use mpcabi from shared libraries and C facades](../../docs/guides/shared-libraries.md).
