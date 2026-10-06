# RPC payload transfer

User-visible calls use ordinary C++ function-pointer types whose signatures may be C ABI-shaped.

Two payload paths are exposed:

1. stack-copied values through trivial types or custom `IpcTypeTraits`;
2. shared-heap raw pointers through `ServerHeap`/`ClientHeap` fixed-address initialization.

Small strings can be copied through the RPC stack by a custom trait. Large strings or buffers should be allocated from the shared heap and passed as ordinary `char*`, `const char*`, or `void*` pointers.

The public API does not expose a heap-offset argument type. If fixed-address heap initialization fails, the connection should fail or the application should choose a different non-copyless signature.
