# How to run a library in another process

The code comes from the [vector_math example](../../examples/vector_math), whose engine stands for the library. Its
header declares a C-style API in C++: free functions, an opaque handle and C++ exceptions.

## Keep the library's header

Callers include the library's header and nothing of mpcabi. Link them with the local implementation, which calls the
library, or with the remote facade, which calls it in a server process, never both. The header states what the remote
facade needs ([vector_math.hpp](../../examples/vector_math/vector_math.hpp)):

<!-- snippet: examples/vector_math/vector_math.hpp#lifetime -->
```cpp
/// Remote mode opens the server's heap config.heapName, connects to the server of config.endpoint and registers
/// config.onRange and config.predicate, the only callbacks that visit_ranges_until() and find_first() then take.
void initialize(const ClientConfig& config);

/// Required once you are done, before main() returns: remote mode closes its connection here, never in a static
/// destructor. Neither initialize() nor shutdown() may run while another function of this API runs.
void shutdown() noexcept;
```

## Implement it locally

The local implementation forwards each function to the library
([vector_math_local.cpp](../../examples/vector_math/vector_math_local.cpp)):

<!-- snippet: examples/vector_math/vector_math_local.cpp#local -->
```cpp
std::uint32_t get_at(const VectorFile file, const std::size_t index)
{
    return engine::get_at(file, index);
}
```

## Write the remote facade

The facade implements the header with the function pointers of a `Client`, one for each wire function: the functions
that the server binds, declared in namespace `wire` of
[vector_math_wire.hpp](../../examples/vector_math/vector_math_wire.hpp). Keep everything it holds in one object that
`initialize()` creates and `shutdown()` destroys
([vector_math_remote.cpp](../../examples/vector_math/vector_math_remote.cpp)), and open the heap before you connect:

<!-- snippet: examples/vector_math/vector_math_remote.cpp#remote-state -->
```cpp
/// What the remote API holds from initialize() to shutdown(). Members are built in order, so the heap opens
/// before connect() maps anything, and destroyed in reverse order, so the callback registrations end while the
/// connection is open.
struct Remote final
{
    explicit Remote(const ClientConfig& config);

    mpcabi::heap::ClientHeap heap;
    rpc::Client client;
    OnRange onRange;
    Predicate predicate;
    wire::OpenVector openVector;
    wire::CloseVector closeVector;
    wire::Length length;
    wire::GetAt getAt;
    wire::LoadRange loadRange;
    wire::SumBuffer sumBuffer;
    wire::WriteAt writeAt;
    wire::CopyRangeToBuffer copyRangeToBuffer;
    wire::VisitRangesUntil visitRangesUntil;
    wire::FindFirst findFirst;
    wire::GetMetadata getMetadata;
    wire::CompareRanges compareRanges;
    wire::Stop stop;
    rpc::CallbackGuard<OnRange> onRangeGuard;
    rpc::CallbackGuard<Predicate> predicateGuard;
};

/// A plain pointer, so that no static destructor closes the connection.
Remote* gRemote = nullptr;
```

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

`Client::close()` must not run in a static destructor of a DLL
([sharp bit 11](../sharp-bits.md#11-close-clients-and-destroy-servers-outside-dllmain-dll-static-destructors-and-handler-locks)),
hence the plain pointer.

## Pass handles as ids

The server receives every argument as the client wrote it, so a forged or stale pointer handle would reach the library
([trust model](../../SECURITY.md#trust-model)). Keep the library's handles in a table, hand out ids, and accept an id
only from the connection that opened it:

<!-- snippet: examples/vector_math/server.cpp#file-table -->
```cpp
/// The open files of every client by id. A file belongs to the connection that opened it: any other id fails as
/// std::invalid_argument, the error of the local API for a null file.
class FileTable final
{
  public:
    wire::FileId add(const vector_math::VectorFile file)
    {
        // From here on the table owns the file: the last reference closes it.
        std::shared_ptr<vector_math::VectorFileOpaque> owned{file, &engine::close_vector};
        const std::lock_guard<std::mutex> lock{mutex_};
        const wire::FileId id = next_++;
        files_.emplace(id, Entry{std::move(owned), rpc::currentConnection()});
        return id;
    }

    /// The file `id` of the calling connection, which stays open until this reference goes.
    std::shared_ptr<vector_math::VectorFileOpaque> get(const wire::FileId id) const
    {
        const std::lock_guard<std::mutex> lock{mutex_};
        return find(id)->second.file;
    }

    void close(const wire::FileId id)
    {
        const std::lock_guard<std::mutex> lock{mutex_};
        files_.erase(find(id));
    }

    /// Closes the files of `connection` and returns how many it had.
    std::size_t closeAll(const rpc::ConnectionId connection)
    {
        const std::lock_guard<std::mutex> lock{mutex_};
        std::size_t closed = 0U;
        for (auto entry = files_.begin(); entry != files_.end();)
        {
            if (entry->second.owner == connection)
            {
                entry = files_.erase(entry);
                ++closed;
            }
            else
            {
                ++entry;
            }
        }
        return closed;
    }

  private:
    struct Entry final
    {
        std::shared_ptr<vector_math::VectorFileOpaque> file;
        rpc::ConnectionId owner;
    };

    std::map<wire::FileId, Entry>::const_iterator find(const wire::FileId id) const
    {
        const auto entry = files_.find(id);
        if ((entry == files_.end()) || (entry->second.owner != rpc::currentConnection()))
        {
            throw std::invalid_argument{"the connection has no open file with this id"};
        }
        return entry;
    }

    mutable std::mutex mutex_;
    std::map<wire::FileId, Entry> files_;
    wire::FileId next_ = 1U;
};
```

Close what a client left open once its connection closed:

<!-- snippet: examples/vector_math/server.cpp#on-disconnect -->
```cpp
// Runs once the connection closed and its last call returned.
options.onDisconnect = [&files](const rpc::ConnectionId connection, const rpc::ReleasedCallback*, std::size_t)
{
    const std::size_t closed = files.closeAll(connection);
    if (closed != 0U)
    {
        std::printf("closed %zu files that connection %u left open\n", closed,
                    static_cast<unsigned int>(connection));
        std::fflush(stdout);
    }
};
```

When the header's handle type is a pointer, the facade carries the id in its bits:

<!-- snippet: examples/vector_math/vector_math_remote.cpp#handles -->
```cpp
// A VectorFile holds the server's id in its bits, as a Windows HANDLE holds a number; nothing dereferences it.
VectorFile handle(const wire::FileId id) noexcept
{
    return reinterpret_cast<VectorFile>(static_cast<std::uintptr_t>(id)); // NOLINT(performance-no-int-to-ptr)
}

wire::FileId id(const VectorFile file) noexcept
{
    return reinterpret_cast<std::uintptr_t>(file);
}
```

## Return statuses across processes

What a server function throws reaches the client as `RemoteError`, whatever its type
([sharp bit 5](../sharp-bits.md#5-exception-types-do-not-cross-processes)). Have each wire function return a status
instead ([vector_math_wire.hpp](../../examples/vector_math/vector_math_wire.hpp)):

<!-- snippet: examples/vector_math/vector_math_wire.hpp#status -->
```cpp
/// What each wire function returns: the server turns the engine's exceptions into statuses, and the client throws
/// the same types again.
enum class Status : std::int32_t
{
    Ok = 0,
    OutOfRange = 1,      ///< std::out_of_range
    InvalidArgument = 2, ///< std::invalid_argument, also for a file that the caller's connection did not open
    Failed = 3,          ///< another exception
    CallFailed = 4       ///< the call failed, as lastErrorCode() says (FailureValue below)
};
```

The server turns the library's exceptions into statuses ([server.cpp](../../examples/vector_math/server.cpp)). A
`wire::Out<T>` parameter is room for a result, which comes back to the client ([pass buffers](#pass-buffers)):

<!-- snippet: examples/vector_math/server.cpp#statuses -->
```cpp
/// Runs `body` and returns its status: the exceptions of the engine stop here, as statuses that cross the process
/// boundary.
template <typename TBody>
wire::Status guarded(const TBody& body) noexcept
{
    try
    {
        body();
        return wire::Status::Ok;
    }
    catch (const std::out_of_range&)
    {
        return wire::Status::OutOfRange;
    }
    catch (const std::invalid_argument&)
    {
        return wire::Status::InvalidArgument;
    }
    catch (...)
    {
        return wire::Status::Failed;
    }
}

/// guarded() that stores what `body` returns in `result`, the room the client made for one value.
template <typename T, typename TBody>
wire::Status guarded(const wire::Out<T> result, const TBody& body) noexcept
{
    return guarded(
        [&]
        {
            if (result.count != 1U)
            {
                throw std::invalid_argument{"the call has no room for one result"};
            }
            *result.data = body();
        });
}

wire::Status get_at(const wire::FileId file, const std::size_t index, const wire::Out<std::uint32_t> value)
{
    return guarded(value, [&] { return engine::get_at(gFiles->get(file).get(), index); });
}
```

## Use `noexcept` pointer types and the last error

Declare the wire functions as `noexcept` pointer types. A failed call through one records the failure as the thread's
last error and, instead of throwing, returns the `FailureValue` of its status type
([errors](../reference/errors.md#report-failures-through-the-c-prototype)). Give that value a status of its own, here
`CallFailed`:

<!-- snippet: examples/vector_math/vector_math_wire.hpp#failure-value -->
```cpp
// A failed call through a wire function pointer returns CallFailed instead of throwing.
template <>
struct FailureValue<vector_math::wire::Status>
{
    static vector_math::wire::Status onFailure(LastErrorCode /*code*/) noexcept
    {
        return vector_math::wire::Status::CallFailed;
    }
};
```

Specialize `FailureValue`, and the `IpcTypeTraits` below, in namespace `mpcabi::rpc`.

Turn the statuses back into exceptions in the facade:

<!-- snippet: examples/vector_math/vector_math_remote.cpp#check -->
```cpp
/// Throws what the engine threw on the server, or the RpcError of a call that failed.
void check(const wire::Status status)
{
    switch (status)
    {
    case wire::Status::Ok:
        return;
    case wire::Status::OutOfRange:
        throw std::out_of_range{"vector range is out of bounds"};
    case wire::Status::InvalidArgument:
        throw std::invalid_argument{"invalid vector argument or file"};
    case wire::Status::CallFailed:
        // FailureValue<Status> says that the call failed; the last error of this thread says why.
        throw rpc::RpcError{mpcabi::lastErrorCode(), mpcabi::lastErrorMessage()};
    default:
        throw std::runtime_error{"the vector server failed"};
    }
}
```

A `noexcept` function of the header then needs no `try`:

<!-- snippet: examples/vector_math/vector_math_remote.cpp#close-vector -->
```cpp
void close_vector(const VectorFile file) noexcept
{
    if (gRemote != nullptr)
    {
        // A noexcept pointer: a failed call returns CallFailed instead of throwing.
        static_cast<void>(gRemote->closeVector(id(file)));
    }
}
```

## Give `get()` a stand-in or a timeout

`get<T>(name)` takes two options, alone or both as `get<T>(name, timeout, standIn)`:

- a stand-in, a function of the `noexcept` type `T` whose result a failed call returns, for a library that reports
  errors through a plain `int` or `long` status or `errno` ([stand-ins](../reference/errors.md#stand-ins));
- a timeout, from 1 ms to 1 h, past which a call fails with `Timeout` and closes the `Client`.

`getManual()` takes a stand-in after the encoder. A `Client` binds each name and type with one set of options: a later
`get()` with others throws `RpcError` (`InvalidArgument`). [How to handle errors](handle-errors.md) says what each
failure means.

## Pass buffers

Wrap each buffer in a type whose `IpcTypeTraits` copies it into the call, with a copy-back for results
([write a trait](pass-buffers.md#write-a-trait-that-checks-what-it-reads)):

<!-- snippet: examples/vector_math/vector_math_wire.hpp#buffers -->
```cpp
/// A C string that travels in the call; the server gets it there, its terminator checked.
struct Text final
{
    const char* data;
};

/// `count` values that travel in the call.
template <typename T>
struct In final
{
    const T* data;
    std::size_t count;
};

/// `count` values that travel in the call and back: once the call returned, mpcabi copies them, as the server left
/// them, to `data`.
template <typename T>
struct Out final
{
    T* data;
    std::size_t count;
};
```

<!-- snippet: examples/vector_math/vector_math_wire.hpp#out-traits -->
```cpp
template <typename T>
struct IpcTypeTraits<vector_math::wire::Out<T>>
{
    static constexpr TransferKind Kind = TransferKind::Custom;

    struct Adapter final
    {
        static void writeArgument(CallWriter& writer, const vector_math::wire::Out<T>& values)
        {
            const RemoteStackAddress<T> address = writer.pushArray(values.data, values.count);
            writer.copyBackOnReturn(values.data, address);
            writer.write(address);
        }

        // pointer() checks that the values lie in the data of the call.
        static vector_math::wire::Out<T> readArgument(CallReader& reader)
        {
            const auto address = reader.read<RemoteStackAddress<T>>();
            return vector_math::wire::Out<T>{reader.pointer(address), address.count()};
        }
    };
};
```

The traits of `In<T>` and `Text` follow the same pattern without the copy-back, and that of `Text` checks the
terminator. An adapter reads pushed data with `CallReader::pointer()`, as a server function that takes a
`RemoteStackAddress` reads it with `currentStackPointer()`
([pass an input buffer](pass-buffers.md#pass-an-input-buffer)).

The facade checks each buffer as the library does, then passes it. `input()` checks values and wraps them in a
`wire::In`; `remote()` returns the object that `initialize()` made, or throws:

<!-- snippet: examples/vector_math/vector_math_remote.cpp#pass-buffers -->
```cpp
std::uint64_t sum_buffer(const std::uint32_t* const values, const std::size_t count)
{
    Remote& state = remote();
    std::uint64_t sum = 0U;
    check(state.sumBuffer(input(values, count), {&sum, 1U}));
    return sum;
}

std::size_t copy_range_to_buffer(const VectorFile file, const std::size_t offset, std::uint32_t* const values,
                                 const std::size_t count)
{
    Remote& state = remote();
    if ((values == nullptr) && (count != 0U))
    {
        throw std::invalid_argument{"buffer is null"};
    }
    check(state.copyRangeToBuffer(id(file), offset, {values, count}));
    return count;
}
```

The buffers of a call must fit in its stack, `ServerOptions::stackBytes`, 64 KiB by default
([limits](../reference/limits.md#runtime-defaults)), or the call fails with `Exhausted`;
[how to pass a buffer and get results back](pass-buffers.md) shows the other ways.

## Pass large data through the heap

Allocate data that is large, or that outlives the call, in a heap that the server owns
([vector_math_engine.cpp](../../examples/vector_math/vector_math_engine.cpp)):

<!-- snippet: examples/vector_math/vector_math_engine.cpp#allocate-range -->
```cpp
std::uint32_t* allocate_range(const std::size_t count)
{
    if (count == 0U)
    {
        return nullptr;
    }
    if (gAllocationMode == AllocationMode::SharedHeap)
    {
        if (gServerHeap == nullptr)
        {
            throw std::runtime_error{"shared heap is not initialized"};
        }
        // malloc returns null instead of throwing when the heap has no room.
        void* const memory = gServerHeap->malloc(sizeof(std::uint32_t) * count);
        if (memory == nullptr)
        {
            throw std::bad_alloc{};
        }
        return static_cast<std::uint32_t*>(memory);
    }
    return new std::uint32_t[count];
}
```

The client checks the pointer and frees the block itself:

<!-- snippet: examples/vector_math/vector_math_remote.cpp#heap-range -->
```cpp
const std::uint32_t* load_range(const VectorFile file, const std::size_t offset, const std::size_t count)
{
    Remote& state = remote();
    const std::uint32_t* range = nullptr;
    check(state.loadRange(id(file), offset, count, {&range, 1U}));
    // The server allocated the range in its heap, which this process maps at the same address.
    // heap() returns the SharedHeap that ClientHeap wraps, which has contains().
    if ((range != nullptr) && !state.heap.heap().contains(range))
    {
        throw std::runtime_error{"the server returned a range outside its heap"};
    }
    return range;
}

void free_range(const std::uint32_t* const values) noexcept
{
    if (gRemote != nullptr)
    {
        // Any process that maps the heap may free its blocks. free takes a non-const pointer, as std::free does.
        gRemote->heap.free(const_cast<std::uint32_t*>(values));
    }
}
```

[How to pass large data through the shared heap](shared-heap.md) creates and opens the heap.

## Receive callbacks

Register each callback once in `initialize()`, paired with the caller's function. `keepCallbackFailure()` keeps the
first exception of a call's handlers in `tCallbackFailure`, a `thread_local`:

<!-- snippet: examples/vector_math/vector_math_remote.cpp#register-callbacks -->
```cpp
// A handler stands for the local function of the config: a call that passes that function sends the
// stub. The exception of a callback waits on the thread of the call, which rethrows it once it returned.
if (onRange != nullptr)
{
    onRangeGuard = client.registerCallbackWithGuard(
        "vector_math.OnRange", onRange,
        [this](rpc::CallbackCall& call, const std::uint32_t* const values, const std::size_t count)
        {
            try
            {
                // The range lies in the server's heap, which this process maps at the same address.
                return onRange(call.resolve(values, heap), count);
            }
            catch (...)
            {
                keepCallbackFailure();
                return 0; // stops the visit
            }
        });
}
```

`requireRegistered()` throws `std::invalid_argument` unless `initialize()` registered the callback, and
`rethrowCallbackFailure()` throws the kept exception:

<!-- snippet: examples/vector_math/vector_math_remote.cpp#visit -->
```cpp
std::size_t visit_ranges_until(const VectorFile file, const std::size_t chunkSize, const OnRange visitor)
{
    Remote& state = remote();
    requireRegistered(visitor, state.onRange);
    std::size_t visited = 0U;
    tCallbackFailure = nullptr;
    const wire::Status status = state.visitRangesUntil(id(file), chunkSize, visitor, {&visited, 1U});
    rethrowCallbackFailure();
    check(status);
    return visited;
}
```

The server declares the stubs in `ServerOptions::callbackStubs`; [how to receive callbacks](callbacks.md) covers the
rest.
