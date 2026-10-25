# How to stop a server and close a client

The code comes from the [vector_math example](../../examples/vector_math) and
[examples/common](../../examples/common).

## Stop from a server function

Call `Server::requestStop()`, which returns at once ([threading](../concepts/threading.md#close-and-stop)). The
example's `stop` reaches the `Server` of `main()` through `StopSignals::request()`, which also records a request made
before `run()` started ([server.cpp](../../examples/vector_math/server.cpp)):

<!-- snippet: examples/vector_math/server.cpp#stop -->
```cpp
// Calls in progress, this one included, finish and get their replies.
wire::Status stop()
{
    gStopSignals->request();
    return wire::Status::Ok;
}
```

Do not call `run()` in a server function: it throws `RpcError` (`RuntimeError`) on the server's own threads. Destroying
the `Server` there only requests the stop, and its threads end once their calls returned.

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
`TransportError` (`Closed`) ([main types](../reference/api.md#main-types)). The remote facade ends its registrations
and closes its `Client` in `shutdown()` ([vector_math_remote.cpp](../../examples/vector_math/vector_math_remote.cpp)):

<!-- snippet: examples/vector_math/vector_math_remote.cpp#initialize -->
```cpp
void initialize(const ClientConfig& config)
{
    if ((config.endpoint == nullptr) || (config.heapName == nullptr))
    {
        throw std::invalid_argument{"remote vector config is incomplete"};
    }
    shutdown();
    gRemote = new Remote{config};
}

void shutdown() noexcept
{
    // The guards wait for their handlers' calls on other threads, then the Client waits for its threads.
    delete gRemote;
    gRemote = nullptr;
}
```

## Prepare a module for unloading

Close the module's clients and destroy its servers before it unloads, outside `DllMain` and static destructors: both
wait for library threads
([sharp bit 16](../sharp-bits.md#16-close-clients-and-destroy-servers-outside-dllmain-dll-static-destructors-and-handler-locks)).
The function pointers that its `get()` calls returned and its callback handlers are code of the module, so nothing may
call them once it is gone. The loader of the [C facade example](../../examples/c_facade) closes its handle, which waits
for the connection's threads, before it unloads the library ([loader.c](../../examples/c_facade/loader.c)).
