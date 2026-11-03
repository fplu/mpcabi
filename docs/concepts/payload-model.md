# Payload model

## Copied and copy-free payloads

A call copies its arguments into the link that both processes map, and the reply copies the result back. Data that an
argument points to travels only when the caller copies it into the call too, through `ManualCall` or a trait
([pass buffers](../guides/pass-buffers.md)). Each copy costs time in proportion to its size, and the arguments and the
result each fit in one stack ([stack negotiation](#stack-negotiation)).

Data in a shared heap does not travel: both processes map the heap, and the call carries a pointer to the data
([shared heap](../guides/shared-heap.md)). The size of the data no longer matters, but the processes share a heap,
someone frees each block, and any process that opens the heap can change the data while another uses it
([trust model](../../SECURITY.md#trust-model)).

## Why a fixed address

Every process maps a heap at the address its owner chose, so a pointer into it is valid in all of them, and C signatures
keep their plain `T*` parameters. Boost.Interprocess solves the same problem with offset pointers, which work at any
address but would turn every pointer of a C API into a type of the library. The price of the fixed address is the
window: the owner reserves the whole heap's range at creation, and a process can open the heap only while nothing else
lies in that range ([shared heap](../guides/shared-heap.md#open-it-in-the-peer)).

## Transfer kinds

`IpcTypeTraits<T>::Kind` says how a type travels:

| Kind | Travels as | Default for |
|---|---|---|
| `Value` | its bytes; a pointer as its address | every type but function pointers; it must be trivially copyable |
| `Custom` | what its adapter writes and reads back | none |
| `Handle` | a pointer as an integer, never dereferenced | none |
| `Callback` | null, or a callback registered on the connection | function pointers |

`Handle` suits a pointer that only its own process dereferences, such as a handle that a server gave a client it trusts.
A server that does not trust its clients hands out ids from a table instead
([pass handles as ids](../guides/wrap-a-c-api.md#pass-handles-as-ids)).

Each call carries a fingerprint of the shape of its signature, kinds included, which the server compares before it reads
an argument; what the types mean is not in it
([sharp bit 6](../sharp-bits.md#6-only-the-shape-of-a-signature-is-checked)).

## Stack negotiation

A stack holds the values of a call from its low end and the data pushed into it from its high end. A mailbox has room
for two stacks: a request uses one for its arguments, a reply one for the returned arguments and one for the result. The
server's `ServerOptions::stackBytes`, rounded up to 64, sizes the stacks of all its connections. A client accepts that
size up to its own `MPCABI_MAX_STACK_BYTES`, and connect fails with `TransportError` (`ProtocolMismatch`) above it. A
copy takes only the used bytes of a stack, so a large stack costs shared memory, not copying time.

## No implicit copies

mpcabi never follows a pointer, a `const char*` included, because it cannot know what the pointer points to: a string, a
binary buffer, a buffer for the server to fill, or data in a heap. The caller says what to copy, with
`ManualCall::pushCString()`, a trait, or `CopyCString` in a callback's stub set; any other pointer arrives as the
sender's address ([sharp bit 1](../sharp-bits.md#1-pointers-and-c-strings-are-not-copied)).
