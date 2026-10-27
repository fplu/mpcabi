# Getting started

Set up mpcabi, then call a function in another process: pass it values and buffers, share memory with it, handle
its failures and let it call you back.

## Set up

On x86-64, you need Git and one of:

- Windows 10 version 1803 or later, with PowerShell 7 and the Desktop development with C++ workload of Visual Studio
  2022, which includes CMake and Ninja;
- Linux, with GCC or Clang, CMake 3.25 or later and Ninja.

[Platforms](reference/platforms.md) lists the compiler versions that CI tests.

On Windows, load the 64-bit tools of Visual Studio into PowerShell, not the 32-bit ones that the Developer PowerShell
shortcut loads:

<!-- run: ci -->
```powershell
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath
& "$vs\Common7\Tools\Launch-VsDevShell.ps1" -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
```

Every other command runs in this PowerShell and in bash. Get the sources:

<!-- illustrative -->
```shell
git clone https://github.com/fplu/mpcabi.git
cd mpcabi
```

Build them. To skip building the tests, add `-DMPCABI_BUILD_TESTS=OFF` to the first command:

<!-- run: ci -->
```shell
cmake -S . -B build/start -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/start
```

## Call a function in another process

Start the minimal example's server, which serves `add` and waits without printing:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_minimal_server
```

Run the client in a second terminal, from the same directory:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_minimal_client
```

It prints the sum and stops the server:

<!-- snippet: examples/minimal/expected_output.txt -->
```text
40 + 2 = 42
```

The server ([examples/minimal/server.cpp](../examples/minimal/server.cpp)) binds `add` by name and serves it on an
endpoint:

<!-- snippet: examples/minimal/server.cpp#add -->
```cpp
int add(const int left, const int right)
{
    return left + right;
}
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

The endpoint is the name that the client connects to, `mpcabi.minimal` here. The `Server` copies the
`FunctionCollection`: bind every function before you build it. `stop()` and `publish()`, in the same file, let a
client stop the server ([stop from a server function](guides/shutdown.md#stop-from-a-server-function)).

The client gets `add` as an ordinary function pointer ([examples/minimal/client.cpp](../examples/minimal/client.cpp)):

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

- Arguments and results pass by value: mpcabi copies the bytes of any trivially copyable type, a struct included.
  Another type, such as `std::string`, fails to compile, and a pointer passes only its address
  ([pass a buffer](#pass-a-buffer)).
- Give `get()` the signature that the server bound: the server checks only its shape
  ([sharp bit 7](sharp-bits.md#7-only-the-shape-of-a-signature-is-checked)).
- A failed call throws `RpcError` by default, also when the server dies
  ([handle a failure](#handle-a-failure-of-the-mpcabi-layer)).

## Pass a buffer

A pointer reaches the server as an address in the client
([sharp bit 1](sharp-bits.md#1-pointers-and-c-strings-are-not-copied)), so copy the data into the call, as
[examples/tutorial](../examples/tutorial) does. Start its server in the first terminal and its client in the second:

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_tutorial_server
```

<!-- run: ci -->
```shell
./build/start/bin/mpcabi_tutorial_client
```

The tutorial also opens a shared heap, which needs its [fault backend](concepts/fault-mapping.md); some containers
refuse it ([troubleshooting](troubleshooting.md#fault-backend)). Among other lines, the client prints these, then
stops the server:

<!-- snippet: examples/tutorial/expected_output.txt#L2-L3 -->
```text
sum of 1 2 3 4 = 10
squares: 1 4 9 16
```

`rpc` stands for `mpcabi::rpc`. The client makes `sum` with `getManual()`, which runs the lambda at each call
([examples/tutorial/client.cpp](../examples/tutorial/client.cpp)):

<!-- snippet: examples/tutorial/client.cpp#sum -->
```cpp
// sum(values, count) copies the count values into the call and passes the server their address.
const auto sum = client.getManual<long long (*)(const int*, std::size_t)>(
    "sum", [](rpc::ManualCall<long long>& call, const int* const values, const std::size_t count)
    { return call.invoke(call.pushArray(values, count)); });
const int numbers[] = {1, 2, 3, 4};
std::printf("sum of 1 2 3 4 = %lld\n", sum(numbers, 4));
```

The server's `sum` ([examples/tutorial/server.cpp](../examples/tutorial/server.cpp)) takes one
`RemoteStackAddress<int>` for the client's two parameters
([why they match](guides/pass-buffers.md#pass-an-input-buffer)). Check the numbers as you would any input from another
process ([trust model](../SECURITY.md#trust-model)):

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

`squares` gets its results back through `pushOutput()` once the call succeeds:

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

A call carries its arguments and pushed buffers in its stack: `ServerOptions::stackBytes`, 64 KiB by default
([limits](reference/limits.md#runtime-defaults)). A push that does not fit throws `StackError` (`Exhausted`); a server
can [raise the size](guides/pass-buffers.md#raise-the-stack-size), and the
[shared heap](#improve-performance-with-the-shared-heap) passes large data without a copy.

## Improve performance with the shared heap

A copy into the call takes longer as the data grows ([performance](../README.md#performance)). Both processes map
the heap at the same address ([why](concepts/payload-model.md#why-a-fixed-address)), so a call passes one pointer into
it, whatever the size of the data.

The server creates the heap:

<!-- snippet: examples/tutorial/server.cpp#heap -->
```cpp
// Before the Server, so that the heap exists for every client that connected. reservedBytes, 256 KiB, holds 4
// segments of segmentBytes, 64 KiB, which the server adds as its allocations need them.
mpcabi::heap::ServerHeap heap{endpoint, 256U << 10U, 64U << 10U};
gHeap = &heap; // for sum_in_heap
```

The client opens it before it connects ([damage](how-to-corrupt.md#mapping-other-memory-into-a-heap-window)); its own
`openHeap()` waits up to 10 s for the server to create it ([shared heap](guides/shared-heap.md#open-it-in-the-peer)):

<!-- snippet: examples/tutorial/client.cpp#open-heap -->
```cpp
// The server names its heap after its endpoint. The heap opens first: connect() maps objects where the system
// chooses, and one of them could take the heap's address range.
mpcabi::heap::ClientHeap heap = openHeap(endpoint);
rpc::Client client = rpc::connect(endpoint);
```

Then it fills a block:

<!-- snippet: examples/tutorial/client.cpp#heap-block -->
```cpp
// Four numbers in a block of the heap, where the server reads them at the same address.
int* const block = static_cast<int*>(heap.malloc(4 * sizeof(int)));
if (block == nullptr)
{
    std::fprintf(stderr, "%s\n", mpcabi::lastErrorMessage());
    return 1;
}
for (int index = 0; index < 4; ++index)
{
    block[index] = index + 1;
}
```

A block fits in one segment, and only the server adds segments
([sharp bit 14](sharp-bits.md#14-one-allocation-fits-in-one-segment-and-only-the-owner-grows-the-heap)).

The client calls `sum_in_heap`:

<!-- snippet: examples/tutorial/client.cpp#heap-call -->
```cpp
// The call carries the block's address and the count, not the numbers.
const auto sumBlock = client.get<long long (*)(const int*, std::size_t)>("sum_in_heap");
std::printf("sum of 1 2 3 4 in a heap block = %lld\n", sumBlock(block, 4));
```

The server checks where the numbers lie ([trust model](../SECURITY.md#trust-model)):

<!-- snippet: examples/tutorial/server.cpp#sum-in-heap -->
```cpp
// Reads the numbers in place, in the heap where the client wrote them.
long long sum_in_heap(const int* const numbers, const std::size_t count)
{
    // The client chose both: check that the numbers fit in one block and lie in the heap. The sum checks no
    // value, so a client that changes them meanwhile changes only the result.
    // heap() returns the SharedHeap that ServerHeap wraps, which has contains().
    const mpcabi::heap::SharedHeap& heap = gHeap->heap();
    if ((count == 0U) || (count > heap.maxAllocationBytes() / sizeof(int)) || !heap.contains(numbers) ||
        !heap.contains(numbers + (count - 1U)))
    {
        throw std::invalid_argument{"the numbers do not lie in the heap"};
    }
    long long total = 0;
    for (std::size_t index = 0; index < count; ++index)
    {
        total += numbers[index];
    }
    return total;
}
```

The client frees the block:

<!-- snippet: examples/tutorial/client.cpp#heap-free -->
```cpp
// sum_in_heap() has returned, so the server no longer reads the block.
heap.free(block);
```

## Handle a failure of the mpcabi layer

A call can fail in mpcabi rather than in the function, as when the server dies and the call throws `TransportError`
([exceptions](reference/errors.md#exception-hierarchy)). A call through a `noexcept` pointer reports the failure
instead, as the C API reports its own errors, and `mpcabi::lastErrorCode()` says why. A failed call may still have run
in the server ([sharp bit 5](sharp-bits.md#5-a-transporterror-during-a-call-leaves-the-outcome-unknown)).

### Through the return value

The server in [tests/docs/getting_started.cpp](../tests/docs/getting_started.cpp) serves a C API whose functions
return a status enum, such as `lib_status lib_reset(int device)`. Specialize `FailureValue` for the enum next to its
declaration, so that every call sees it; without it, a failed call returns 0, here `LIB_OK`:

<!-- snippet: tests/docs/getting_started.cpp#gs-return-failure-value -->
```cpp
namespace mpcabi::rpc
{
    // A failed call reports LIB_DISCONNECTED.
    template <>
    struct FailureValue<lib_status>
    {
        static lib_status onFailure(LastErrorCode /*code*/) noexcept
        {
            return LIB_DISCONNECTED;
        }
    };
} // namespace mpcabi::rpc
```

Get `lib_reset` as a `noexcept` pointer:

<!-- snippet: tests/docs/getting_started.cpp#gs-return-call -->
```cpp
const auto lib_reset = client.get<lib_status (*)(int device) noexcept>("lib_reset");
const lib_status before = lib_reset(1); // LIB_OK, from the server
client.close();                         // from here on, calls fail as when the server dies
const lib_status after = lib_reset(1);  // LIB_DISCONNECTED, and mpcabi::lastErrorCode() is Closed
```

`FailureValue` takes only an enum, a class or a pointer to one. For an `int` result, give `get()` a stand-in: a
function whose result a failed call returns ([stand-ins](reference/errors.md#stand-ins)):

<!-- snippet: tests/docs/errors.cpp#stand-in -->
```cpp
// lib_seek() returns the new position, or -1 with errno set.
using LibSeek = int (*)(int file, int offset) noexcept;
const LibSeek lib_seek = client.get<LibSeek>("lib_seek",
                                             [](int, int) noexcept
                                             {
                                                 errno = EIO;
                                                 return -1;
                                             });
```

### Through a parameter

`lib_temperature()` returns a temperature and writes its status through a `lib_status*`. Make it with `getManual()`
and `pushOutput()`, as for `squares`:

<!-- snippet: tests/docs/getting_started.cpp#gs-param -->
```cpp
// Reserves room for the status in the call; what the server writes there comes back to *status.
const auto lib_temperature = client.getManual<int (*)(int device, lib_status* status) noexcept>(
    "lib_temperature", [](rpc::ManualCall<int>& call, const int device, lib_status* const status)
    { return call.invoke(device, call.pushOutput(status, 1U)); });
```

A failed call returns 0 and `FailureValue<lib_status>` writes `LIB_DISCONNECTED` to `*status`, so check the status
before you use the result:

<!-- snippet: tests/docs/getting_started.cpp#gs-param-read -->
```cpp
lib_status status = LIB_OK;
const int celsius = lib_temperature(3, &status);
if (status == LIB_DISCONNECTED)
{
    std::fprintf(stderr, "no temperature: %s\n", mpcabi::lastErrorMessage());
}
```

### Through both at once

`lib_wait()` returns whether the wait worked and writes the job's own status through `job_status`:

<!-- snippet: tests/docs/getting_started.cpp#gs-both -->
```cpp
// lib_wait() reserves one lib_status in the call; what the server writes there comes back to job_status.
const auto lib_wait = client.getManual<lib_status (*)(int job, lib_status* job_status) noexcept>(
    "lib_wait", [](rpc::ManualCall<lib_status>& call, const int job, lib_status* const jobStatus)
    { return call.invoke(job, call.pushOutput(jobStatus, 1U)); });
```

A failed call fills both from the same `FailureValue<lib_status>` ([errors](reference/errors.md#failurevalue)):

<!-- snippet: tests/docs/getting_started.cpp#gs-both-failed -->
```cpp
lib_status jobStatus = LIB_OK;
const lib_status waited = lib_wait(7, &jobStatus); // LIB_DISCONNECTED, and so is jobStatus
```

### Give a call a timeout

A call waits as long as the server hangs, unless its pointer has a timeout
([sharp bit 4](sharp-bits.md#4-a-call-waits-without-a-timeout)):

<!-- snippet: tests/docs/getting_started.cpp#gs-timeout -->
```cpp
// Without a reply within 100 ms, lib_flush() returns LIB_DISCONNECTED and closes the Client.
using LibFlush = lib_status (*)(int device) noexcept;
const LibFlush lib_flush = client.get<LibFlush>("lib_flush", std::chrono::milliseconds{100});
const lib_status status = lib_flush(0);
const bool timedOut = mpcabi::lastErrorCode() == mpcabi::LastErrorCode::Timeout;
```

For a stand-in, pass both: `get<T>(name, timeout, standIn)`. The server function runs on; connect again
([threading](concepts/threading.md#timeouts)).

## Use mpcabi in your own project

Install mpcabi, then build `examples/minimal` against it as a separate project:

<!-- run: ci -->
```shell
cmake --install build/start --prefix install/start
cmake -S examples/minimal -B build/minimal -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$PWD/install/start"
cmake --build build/minimal
```

Your project needs these lines without the `if` ([examples/minimal/CMakeLists.txt](../examples/minimal/CMakeLists.txt)):

<!-- snippet: examples/minimal/CMakeLists.txt#find-package -->
```cmake
if(NOT TARGET mpcabi::rpc) # mpcabi's own build defines it
    find_package(mpcabi 0.1 CONFIG REQUIRED)
endif()
target_link_libraries(mpcabi_minimal_server PRIVATE mpcabi::rpc)
target_link_libraries(mpcabi_minimal_client PRIVATE mpcabi::rpc)
```

Run the server and the client as before:

<!-- run: ci -->
```shell
./build/minimal/mpcabi_minimal_server
```

<!-- run: ci -->
```shell
./build/minimal/mpcabi_minimal_client
```

With MSVC, a Debug build of your project needs a Debug install of mpcabi, or the link fails with `LNK2038`
([runtime library](guides/cmake-integration.md#match-the-msvc-runtime-and-debug-postfix)). To build mpcabi inside
your project instead, use `add_subdirectory()` or `FetchContent` ([CMake integration](guides/cmake-integration.md)).

## Advanced

### Let the server call you back

Both programs declare `using OnNumber = void (*)(int number);`. The server declares a stub, a function in its process
that runs the handler a client registers on it:

<!-- snippet: examples/tutorial/server.cpp#callback-stubs -->
```cpp
// One stub of OnNumber, so one OnNumber registration at a time across all clients.
rpc::ServerOptions options{};
options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<OnNumber, 1>{"OnNumber"}};
rpc::Server server{endpoint, functions, options};
```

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

The client registers a handler for the life of the guard and passes the guard's stub:

<!-- snippet: examples/tutorial/client.cpp#count -->
```cpp
// The handler runs on this thread while count() runs in the server.
std::string called;
const rpc::CallbackGuard<OnNumber> onNumber = client.registerCallbackWithGuard<OnNumber>(
    "OnNumber", [&called](rpc::CallbackCall&, const int number) { called += ' ' + std::to_string(number); });
client.get<void (*)(int, OnNumber)>("count")(3, onNumber.get());
std::printf("count to 3:%s\n", called.c_str());
```

The handler runs on the calling thread, so it writes `called` without a lock. A server that keeps the pointer and
calls it later runs the handler on a thread of the `Client` ([sharp bit 8](sharp-bits.md#8-callbacks-run-on-other-threads)).

### Keep a C++ container in the heap

A standard container takes its storage from the heap through `SharedHeapAllocator<T>`:

<!-- snippet: examples/tutorial/client.cpp#sum-in-heap -->
```cpp
// A vector whose numbers lie in the heap, at the same address in both processes; it frees them when it ends.
// heap() returns the SharedHeap that ClientHeap wraps, which the allocator takes.
const mpcabi::heap::SharedHeapAllocator<int> allocator{heap.heap()};
const std::vector<int, mpcabi::heap::SharedHeapAllocator<int>> heapNumbers({1, 2, 3, 4}, allocator);
// An ordinary function pointer: the call carries the address and the count, never the numbers.
const auto sumInHeap = client.get<long long (*)(const int*, std::size_t)>("sum_in_heap");
std::printf("sum of 1 2 3 4 in the heap = %lld\n", sumInHeap(heapNumbers.data(), heapNumbers.size()));
```

Only the elements lie in the heap, not the vector object or what an element such as a `std::string` allocates. They
take one block, so a vector that outgrows a segment throws `std::bad_alloc`
([containers](guides/shared-heap.md#keep-a-container-in-the-heap)).

## Next steps

- [Sharp bits](sharp-bits.md): the behaviors that surprise C++ programmers new to mpcabi.
- [How to pass a buffer and get results back](guides/pass-buffers.md),
  [how to pass large data through the shared heap](guides/shared-heap.md) and
  [how to receive callbacks from the server](guides/callbacks.md).
- [Errors](reference/errors.md): what each error code means, and what your program should do.
- [The documentation](README.md), by question.
