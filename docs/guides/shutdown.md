# How to stop a server and close a client

The code comes from the [vector_math example](../../examples/vector_math) and
[examples/common](../../examples/common), whose `StopSignals` stops a server on request, on Ctrl+C and, on POSIX, on
SIGTERM. It is not part of mpcabi: copy its two files into your project, under the MIT license that they carry.

## Stop from a server function

Call `Server::requestStop()`, which returns at once ([threading](../concepts/threading.md#close-and-stop)). A server
function reaches the `Server` through a pointer that `main()` sets. A client can call before `main()` sets it, so record
the request and apply it then. `StopSignals` does both under one mutex
([stop_signals.cpp](../../examples/common/stop_signals.cpp)):

<!-- snippet: examples/common/stop_signals.cpp#request-and-run -->
```cpp
void StopSignals::request() noexcept
{
    const std::lock_guard<std::mutex> lock{mutex_};
    requested_ = true;
    if (server_ != nullptr)
    {
        server_->requestStop();
    }
}

void StopSignals::run(mpcabi::rpc::Server& server)
{
    // Detaches the server however run() ends, so request() never reaches it afterwards.
    struct Attachment final
    {
        StopSignals& owner;

        ~Attachment()
        {
            const std::lock_guard<std::mutex> lock{owner.mutex_};
            owner.server_ = nullptr;
        }
    };
    {
        const std::lock_guard<std::mutex> lock{mutex_};
        server_ = &server;
        if (requested_)
        {
            server.requestStop();
        }
    }
    const Attachment attachment{*this};
    server.run();
}
```

`StopSignals::run()` adds three steps to `Server::run()`: it sets the pointer, applies an earlier request, and clears
the pointer however `run()` ends. The vector_math server's `stop` calls `request()`
([server.cpp](../../examples/vector_math/server.cpp)):

<!-- snippet: examples/vector_math/server.cpp#stop -->
```cpp
// Calls in progress, this one included, finish and get their replies.
wire::Status stop()
{
    gStopSignals->request();
    return wire::Status::Ok;
}
```

The minimal example records the request with a mutex and two globals instead
([examples/minimal/server.cpp](../../examples/minimal/server.cpp)). Do not call `run()` in a server function: it throws `RpcError`
(`RuntimeError`) on the server's own threads.

## Stop on Ctrl+C or SIGTERM

Turn the signal into the same request, outside any signal handler. On POSIX, block SIGINT and SIGTERM first thing in
`main()`, before any thread starts, mpcabi's included, and take them on a thread of your own
([stop_signals.cpp](../../examples/common/stop_signals.cpp)):

<!-- snippet: examples/common/stop_signals.cpp#posix-waiter -->
```cpp
sigset_t signals;
sigemptyset(&signals);
sigaddset(&signals, SIGINT);
sigaddset(&signals, SIGTERM);
// Threads inherit the mask of the thread that starts them, so no later thread gets these signals.
const int blocked = ::pthread_sigmask(SIG_BLOCK, &signals, nullptr);
if (blocked != 0)
{
    throw std::system_error{blocked, std::generic_category(), "pthread_sigmask"};
}
// sigwait() takes them outside any signal handler, so request() may lock a mutex and call mpcabi.
waiter_ = std::thread{[this, signals]
                      {
                          int number = 0;
                          while ((::sigwait(&signals, &number) == 0) && !closing_.load())
                          {
                              request();
                          }
                      }};
```

On Windows, register a console control handler:

<!-- snippet: examples/common/stop_signals.cpp#windows-handler -->
```cpp
// Windows runs it on a thread of its own for each Ctrl+C or Ctrl+Break; TRUE keeps the process alive.
BOOL WINAPI onConsoleControl(const DWORD event) noexcept
{
    if ((event != CTRL_C_EVENT) && (event != CTRL_BREAK_EVENT))
    {
        return FALSE;
    }
    const std::lock_guard<std::mutex> lock{gHandlerMutex};
    if (gStopSignals != nullptr)
    {
        gStopSignals->request();
    }
    return TRUE;
}
```

To try it, start the server in a terminal and press Ctrl+C, or on Linux send it SIGTERM with `kill`: it exits with
code 0.

## Release handler state after `run()` returns

<!-- snippet: examples/vector_math/server.cpp#server-main -->
```cpp
examples::StopSignals stopSignals; // before anything starts a thread
gStopSignals = &stopSignals;
// The heap exists before the Server, so every client that connected can open it.
mpcabi::heap::ServerHeap heap{heapName, HeapReservedBytes, HeapSegmentBytes, HeapMaxSegments};
engine::initialize_server(heap);
FileTable files;
gFiles = &files;
{
    rpc::Server server{endpoint, makeFunctions(), makeOptions(files)};
    stopSignals.run(server); // returns once the last call returned and every onDisconnect ran
}
// No server function runs any more: release what they used.
engine::shutdown();
```

## Close a client

`Client::close()`, which the destructor calls, ends the connection: calls in progress on other threads fail with
`TransportError` (`Closed`) ([main types](../reference/api.md#main-types)). The remote facade of vector_math ends its
registrations and closes its `Client` in `shutdown()` ([remote facade](wrap-a-c-api.md#write-the-remote-facade)).

## Prepare a module for unloading

Close the module's clients and destroy its servers before it unloads, outside `DllMain` and static destructors: both
wait for library threads
([sharp bit 12](../sharp-bits.md#12-close-clients-and-destroy-servers-outside-dllmain-dll-static-destructors-and-handler-locks)).
The function pointers that its `get()` calls returned and its callback handlers are code of the module, so nothing may
call them once it is gone. The loader of the [C facade example](../../examples/c_facade) closes its handle, which waits
for the connection's threads, before it unloads the library ([loader.c](../../examples/c_facade/loader.c)).
