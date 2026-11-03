# Architecture

## Layers

mpcabi is one library in four parts. `mpcabi::os` wraps shared memory, address-space reservations and liveness tokens;
`mpcabi::thread` adds the words that threads of different processes sleep on, and the heap's mutex; `mpcabi::rpc` makes
calls and callbacks; `mpcabi::heap` keeps a heap that every process maps at one address, with a C API. rpc and heap
build on os and thread, not on each other. The four CMake targets each link the whole library, which holds the state
that a process needs once: thread links, the last error, the callback types bound, the fault backend.

## Server and client

A `Server` serves a copy of a `FunctionCollection` under an endpoint name, and `connect()` opens a `Client` to it. A
call writes its arguments into memory that both processes map, wakes a thread of the server and sleeps until the reply.
There is no socket and no serialization format: arguments travel as their bytes ([payload model](payload-model.md)).

## Function pointers and callback stubs

`Client::get<T>()` returns an ordinary function pointer of type `T`, which you call and store like any other. It points
to a thunk, a small function that mpcabi compiles from `T` in the client. Each module holds `MPCABI_MAX_FUNCTION_COUNT`
thunks per signature, and `get()` binds a free one to the connection and the function name; a call through the thunk
looks up that binding. The limit thus bounds the `get()` pointers of one signature that a module holds at once, for all
its clients, and sets the code that each source file calling `get<T>()` compiles
([limits](../reference/limits.md#build-time-limits)). A closed `Client` frees its thunks. Once all were used, a new
`get()` takes the oldest freed one, and a pointer kept past its `Client` then calls the new binding
([sharp bit 8](../sharp-bits.md#8-kept-pointers-can-reach-another-connection)).

A callback stub goes the other way: a function of the server process that runs a client's handler. A
`CallbackStubSet<T, N>` compiles `N` stubs of type `T`, and a registration binds a free one to its handler
([callbacks](../guides/callbacks.md)). A stub has one address in the process, so the stubs of a type serve every
connection of every `Server` there. Size `N` to the registrations of `T` that all clients hold at once; a stub that a
client released counts until the server's release hook returned ([threading](threading.md#callbacks)).

## Listener, control block, links and watchers

<!-- diagram -->
```text
client process                                          server process

connect() ------------- listener <endpoint>.l ------->  accept thread (one per Server)
watcher M  <---------- control block (one per -------->  watcher N
                        connection: doorbells,
                        link requests, releases)
thread T   ----------- call link (one per T) --------->  server thread S_T
thread D_E <---------- callback link (one per E) ------  server thread E
```

The server creates every object; the client opens them. A connect claims one of the listener's 64 slots until the accept
thread answers, so the slots bound connects in progress, not connections. Each connection has a control block and a
watcher on each side. Each client thread that calls gets a call link and a server thread S_T of its own; each server
thread E that calls the client back outside a call of that client gets a callback link and a client thread D_E. A link
holds one mailbox per direction, and a nested request travels on the link of the call that waits for it.

This keeps the threads of a call where an in-process call would keep them: calls from different client threads run at
once, a server function's `thread_local` state belongs to one client thread, and a callback during a call runs on the
thread that waits in it ([threading](threading.md#thread-map)). The watchers start the threads of new links, pass on
releases, and close the connection when the peer dies or leaves.

## Shared objects

| Object | Name | Linux name removed | Windows object gone |
|---|---|---|---|
| Listener | `<endpoint>.l` | when the server stops | with its last handle |
| Control block | `<endpoint>.<nonce>.k<connection id>` | once the client opened it | with its last handle |
| Call link, callback link | `<endpoint>.<nonce>.c<serial>`, `.b<serial>` | once the peer opened it | with its last handle |
| Heap control object, segment | `<name>.heap.control`, `<name>.heap.segment.<index>` | when the owner closes the heap | with its last handle |

Linux keeps a name in `/dev/shm` until a process removes it, so the names of a process that died stay: its listener, the
objects that no client opened yet, a heap. A server that starts on an endpoint takes its listener over in place, with a
new nonce, once the old owner's liveness token is free; while the owner lives, the new `Server` fails with
`endpoint <endpoint> is in use by a live server`. Windows keeps an object while any process holds a handle to it, and
its name with it. Namespaces and permissions decide who opens the objects ([permissions](../guides/permissions.md)).

## Memory per connection and per link

A creator gives each object all its memory at once: Windows commits the whole section, and Linux allocates every page
with `posix_fallocate`. A full system then fails the creation instead of a later access in the middle of a call. A link
holds four stacks of `ServerOptions::stackBytes`, two per mailbox, and a control block grows with
`ServerOptions::maxLinksPerConnection` ([limits](../reference/limits.md#memory-per-link)). A heap reserves its window as
address space and creates each segment in full when the owner adds it.

## Validation

Each side checks a copy of mpcabi's own data in the shared objects before it uses it, and nothing that calls carry
([what mpcabi checks](../../SECURITY.md#what-mpcabi-checks), [trust model](../../SECURITY.md#trust-model)).
