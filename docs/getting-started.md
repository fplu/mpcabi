# Getting started

Build mpcabi, call a function in another process, pass it a buffer and let it call you back.

## What you will build

A server process that offers functions, and a client process that calls them through ordinary function pointers. At
the end the client prints:

<!-- snippet: examples/tutorial/expected_output.txt -->
```text
40 + 2 = 42
sum of 1 2 3 4 = 10
squares: 1 4 9 16
count to 3: 1 2 3
```

## Before you start

You need Git and one of:

- Windows 10 version 1803 or later on x64, with Visual Studio 2022 and its Desktop development with C++ workload,
  which includes CMake and Ninja;
- Linux on x86-64, with GCC 13 or Clang 18, CMake 3.25 or later and Ninja.

On Windows, run the commands in PowerShell after loading the 64-bit tools of Visual Studio. The Developer PowerShell
shortcut loads the 32-bit tools, which mpcabi does not build with.

<!-- run: ci -->
```powershell
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath
& "$vs\Common7\Tools\Launch-VsDevShell.ps1" -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
```

Every other command runs unchanged in this PowerShell and in bash.

## Build mpcabi

Get the sources:

<!-- illustrative -->
```shell
git clone https://github.com/fplu/mpcabi.git
cd mpcabi
```

Configure and build them; the executables go to `build/start/bin`:

<!-- run: ci -->
```shell
cmake -S . -B build/start -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/start
```

## Run a server and a client

Start the server. It waits for clients:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_minimal_server
```

Open a second terminal in the same directory and run the client:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_minimal_client
```

The client prints the sum that the server computed, then stops the server, and both processes exit:

<!-- snippet: examples/minimal/expected_output.txt -->
```text
40 + 2 = 42
```

The client waits up to 10 s for the server, so either can start first. With no server, it prints this after 10 s:

<!-- message -->
```text
no listener of endpoint <endpoint> answered within the handshake timeout: <os message>
```

## Read the code

The server binds its functions by name ([examples/minimal/server.cpp](../examples/minimal/server.cpp)):

<!-- snippet: examples/minimal/server.cpp#server-functions -->
```cpp
namespace
{
    std::mutex gMutex;
    mpcabi::rpc::Server* gServer = nullptr;
    bool gStopRequested = false;

    int add(const int left, const int right)
    {
        return left + right;
    }

    // A client can call stop() before main() publishes the Server: publish() then applies the request.
    void stop()
    {
        const std::lock_guard<std::mutex> lock{gMutex};
        gStopRequested = true;
        if (gServer != nullptr)
        {
            gServer->requestStop();
        }
    }

    void publish(mpcabi::rpc::Server& server)
    {
        const std::lock_guard<std::mutex> lock{gMutex};
        gServer = &server;
        if (gStopRequested)
        {
            server.requestStop();
        }
    }
} // namespace
```

<!-- snippet: examples/minimal/server.cpp#server-main -->
```cpp
mpcabi::rpc::FunctionCollection functions;
functions.bind("add", &add);
functions.bind("stop", &stop);
mpcabi::rpc::Server server{endpoint, functions}; // clients can connect from here on
publish(server);                                 // stop() calls requestStop() on it
server.run(); // returns once the server stopped and every client disconnected
```

- The `Server` serves a copy of the `FunctionCollection`, so bind every function before building it.
- `stop()` runs on a server thread, and `requestStop()` lets the calls in progress, `stop()` included, finish and get
  their replies.

The client asks for a function pointer per name ([examples/minimal/client.cpp](../examples/minimal/client.cpp)):

<!-- snippet: examples/minimal/client.cpp#client-main -->
```cpp
try
{
    // Waits up to 10 s for the server to start.
    mpcabi::rpc::Client client = mpcabi::rpc::connect(endpoint);
    const auto add = client.get<int (*)(int, int)>("add");
    const auto stop = client.get<void (*)()>("stop");
    std::printf("40 + 2 = %d\n", add(40, 2)); // add() runs in the server process
    stop();
}
catch (const mpcabi::rpc::RpcError& error)
{
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
```

- A call through `add` blocks until the server's reply arrives, without a timeout.
- Failures throw `mpcabi::rpc::RpcError` or a class derived from it; its `code()` says which failure.

## Copy a buffer to the server and back

mpcabi copies arguments, never what a pointer points to: a pointer argument reaches the server as an address in the
client ([sharp bit 1](sharp-bits.md#1-pointers-and-c-strings-are-not-copied)). The tutorial copies the values
themselves. Start its server in the first terminal and its client in the second:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_tutorial_server
```

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_tutorial_client
```

The client prints the four lines of [What you will build](#what-you-will-build). For `sum`, it makes a function that
copies the values into the call ([examples/tutorial/client.cpp](../examples/tutorial/client.cpp)):

<!-- snippet: examples/tutorial/client.cpp#sum -->
```cpp
// sum(values, count) copies the count values into the call and passes the server their address.
const auto sum = client.getManual<long long (*)(const int*, std::size_t)>(
    "sum", [](rpc::ManualCall<long long>& call, const int* const values, const std::size_t count)
    { return call.invoke(call.pushArray(values, count)); });
const int numbers[] = {1, 2, 3, 4};
std::printf("sum of 1 2 3 4 = %lld\n", sum(numbers, 4));
```

The server reads them where the call carries them ([examples/tutorial/server.cpp](../examples/tutorial/server.cpp)).
They are what the client wrote: check them as you would any input from another process
([trust model](../SECURITY.md#trust-model)).

<!-- snippet: examples/tutorial/server.cpp#sum -->
```cpp
// The numbers that the client copied into the call; currentStackPointer() checks that they lie inside it.
long long sum(const rpc::RemoteStackAddress<int> numbers)
{
    const int* const data = rpc::currentStackPointer(numbers);
    long long total = 0;
    for (std::size_t index = 0; index < numbers.count(); ++index)
    {
        total += data[index];
    }
    return total;
}
```

For `squares`, the server fills a buffer of the client:

<!-- snippet: examples/tutorial/client.cpp#squares -->
```cpp
// squares(buffer, count) reserves count numbers in the call; what the server writes there comes back to buffer.
const auto squares = client.getManual<void (*)(int*, std::size_t)>(
    "squares", [](rpc::ManualCall<void>& call, int* const buffer, const std::size_t count)
    { call.invoke(call.pushOutput(buffer, count)); });
int results[4] = {};
squares(results, 4);
std::printf("squares: %d %d %d %d\n", results[0], results[1], results[2], results[3]);
```

<!-- snippet: examples/tutorial/server.cpp#squares -->
```cpp
// Fills the client's buffer, which mpcabi copies back once this returns.
void squares(const rpc::RemoteStackAddress<int> results)
{
    int* const data = rpc::currentStackPointer(results);
    for (std::size_t index = 0; index < results.count(); ++index)
    {
        const int number = static_cast<int>(index) + 1;
        data[index] = number * number;
    }
}
```

## Let the server call you back

The server declares the callback type `OnNumber` by name:

<!-- snippet: examples/tutorial/server.cpp#callback-stubs -->
```cpp
// One stub of OnNumber, so one OnNumber registration at a time across all clients.
rpc::ServerOptions options{};
options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnNumber, 1>{"OnNumber"}};
rpc::Server server{endpoint, functions, options};
```

Its `count` calls the function pointer it receives:

<!-- snippet: examples/tutorial/server.cpp#count -->
```cpp
// Calls the client's onNumber for 1 to last while the client waits in this call.
void count(const int last, const OnNumber onNumber)
{
    for (int number = 1; number <= last; ++number)
    {
        onNumber(number);
    }
}
```

The client registers a handler, which lasts as long as the guard, and passes the stub that the guard holds:

<!-- snippet: examples/tutorial/client.cpp#count -->
```cpp
// The handler runs on this thread while count() runs in the server.
std::string called;
const rpc::CallbackGuard<OnNumber> onNumber = client.registerCallbackWithGuard<OnNumber>(
    "OnNumber", [&called](rpc::CallbackCall&, const int number) { called += ' ' + std::to_string(number); });
client.get<void (*)(int, OnNumber)>("count")(3, onNumber.get());
std::printf("count to 3:%s\n", called.c_str());
```

The last line of the output collects the numbers that the handler received:

<!-- snippet: examples/tutorial/expected_output.txt#L4-L4 -->
```text
count to 3: 1 2 3
```

## Use mpcabi in your own project

Install mpcabi into `install/start`, then build `examples/minimal` on its own against it, as your project would:

<!-- run: ci -->
```shell
cmake --install build/start --prefix install/start
cmake -S examples/minimal -B build/minimal -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$PWD/install/start"
cmake --build build/minimal
```

Its `CMakeLists.txt` finds the package and links `mpcabi::rpc`
([examples/minimal/CMakeLists.txt](../examples/minimal/CMakeLists.txt)):

<!-- snippet: examples/minimal/CMakeLists.txt#find-package -->
```cmake
if(NOT TARGET mpcabi::rpc) # mpcabi's own build defines it
    find_package(mpcabi 0.1 CONFIG REQUIRED)
endif()
target_link_libraries(mpcabi_minimal_server PRIVATE mpcabi::rpc)
target_link_libraries(mpcabi_minimal_client PRIVATE mpcabi::rpc)
```

Run the pair again, the server in the first terminal and the client in the second; the client prints `40 + 2 = 42`:

<!-- run: ci -->
```shell
./build/minimal/mpcabi_minimal_server
```

<!-- run: ci -->
```shell
./build/minimal/mpcabi_minimal_client
```

## Next steps

- [Sharp bits](sharp-bits.md): the behaviors that surprise C++ programmers new to mpcabi.
- [How to pass a buffer and get results back](guides/pass-buffers.md) and
  [how to receive callbacks from the server](guides/callbacks.md).
- [How to add mpcabi to a CMake project](guides/cmake-integration.md).
- [The documentation](README.md), by question.
