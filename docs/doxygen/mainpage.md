# mpcabi API reference

mpcabi calls functions with C-ABI-shaped signatures in another process on the same machine, through shared memory. A
\ref mpcabi::rpc::Server "Server" serves the functions of a \ref mpcabi::rpc::FunctionCollection "FunctionCollection";
\ref mpcabi::rpc::connect "connect()" returns a \ref mpcabi::rpc::Client "Client", whose `get()` gives function
pointers that call them. \ref mpcabi::heap::ServerHeap "ServerHeap" and \ref mpcabi::heap::ClientHeap "ClientHeap"
map a heap at the same address in every process, and `<mpcabi/c_api.h>` is the C API. mpcabi forwards arguments,
buffers and pointers unchecked and validates only its own metadata (SECURITY.md, Trust model).

A server, from examples/minimal/server.cpp:

\snippet minimal/server.cpp server-main

A client, from examples/minimal/client.cpp:

\snippet minimal/client.cpp client-main

SECURITY.md, and docs/README.md, which leads to the guides, are in the source tree and under share/doc/mpcabi in an
installed mpcabi.
