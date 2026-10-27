# How to let other users and sessions connect

Any process that may open a server's objects can connect, without authentication
([trust model](../../SECURITY.md#trust-model)). The code comes from
[tests/docs/permissions.cpp](../../tests/docs/permissions.cpp).

## Choose the namespace

On Windows, objects live in the creator's session (`Local`, the default) or in every session (`Global`). For peers in
other sessions, such as a service and a desktop application, every process of the endpoint names `Global`:

<!-- snippet: tests/docs/permissions.cpp#namespace -->
```cpp
// For peers in other sessions; every process of the endpoint names the same namespace.
rpc::ServerOptions serverOptions{};
serverOptions.access.objectNamespace = mpcabi::os::ObjectNamespace::Global;
rpc::ConnectOptions connectOptions{};
connectOptions.access.objectNamespace = mpcabi::os::ObjectNamespace::Global;
```

Outside session 0, creating `Global\` sections needs `SeCreateGlobalPrivilege`, so the server and the heap owner need it
there; without it the `Server` constructor throws `RpcError` (`OsError`), and a heap owner `HeapError` (`OsError`),
whose message names the privilege. POSIX ignores the namespace.

## Grant rights with an SDDL

On Windows, an object gets the default DACL of its creator unless `ObjectAccess::windowsSecurityDescriptor` names an
SDDL string, which mpcabi copies ([defaults](../reference/limits.md#runtime-defaults)):

<!-- snippet: tests/docs/permissions.cpp#sddl -->
```cpp
// Read, write and execute for every account that logged on, the creator's included. The client's descriptor
// covers the mutexes that it creates to show that it lives, which the server opens.
serverOptions.access.windowsSecurityDescriptor = "D:P(A;;GRGWGX;;;AU)";
connectOptions.access.windowsSecurityDescriptor = "D:P(A;;GRGWGX;;;AU)";
```

With this SDDL, any account that logged on can connect, call every function and break the connection
([trust model](../../SECURITY.md#trust-model)). A process that opens an object asks only for the rights it uses, all
within `GR|GW|GX`: grant them to every account whose processes open the objects. For a server running as LocalSystem
whose clients are interactive users, `D:P(A;;GA;;;SY)(A;;GRGWGX;;;IU)` fits.

## Set POSIX mode bits

<!-- snippet: tests/docs/permissions.cpp#posix-mode -->
```cpp
// Read and write for the creator's account and group, whatever the umask.
serverOptions.access.posixMode = 0660U;
```

The mode, `0600` by default, applies to every object the server creates: the listener `/dev/shm/<endpoint>.l`, which
keeps its name, and the objects of each connection, whose names go once the client opened them. Peers of other accounts
need read and write, so share a group with them and use `0660`. `ConnectOptions` ignores the mode: a client creates no
object there, and locks bytes of the server's objects to show that it lives.

## Do the same for heaps

<!-- snippet: tests/docs/permissions.cpp#heap -->
```cpp
// The owner applies all of it; an opener passes options with the same namespace.
mpcabi::heap::HeapOptions heapOptions{};
heapOptions.access = serverOptions.access;
// reservedBytes 256 KiB, segmentBytes 64 KiB, maxSegments 4.
const mpcabi::heap::ServerHeap heap{heapName.c_str(), 262144U, 65536U, 4U, heapOptions};
```

The owner applies the namespace, the SDDL and the mode to the heap's control object, segments and lock. In C,
`mpcabi_heap_options` has `windows_global_namespace`, `windows_security_descriptor` and `posix_mode`
([C API](../reference/c-api.md)).

## Check from the peer's account

Run a client or a heap opener as the peer's account; [the minimal client](../../examples/minimal) takes the endpoint as
its argument. A connect that the permissions refuse times out, and a heap open fails, with `errno 13`, or error 5 on
Windows, in the message ([connect](../troubleshooting.md#connect-timeout), [heap](../troubleshooting.md#heap-open-failed)).
On Linux, `ls -l /dev/shm/<endpoint>.l` shows the owner, group and mode of the listener.
