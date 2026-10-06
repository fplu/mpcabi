# Detail safety boundary

This directory contains helpers that perform operations normally avoided in MISRA-oriented code:
address-to-pointer conversion, pointer-to-address conversion, function-pointer byte transport, fixed-capacity string
building, monotonic-deadline retry handling, and raw-storage object access.

Project code should use these helpers instead of repeating the operations locally. Each helper documents its permitted
inputs and the invariant that makes the operation acceptable.

These headers are installed because public templates depend on them, but they are not a public compatibility surface.
User code should include documented public headers such as `<mpcabi.hpp>`, `<mpcabi/rpc.hpp>`, or `<mpcabi/heap.hpp>`.
Names, layout, and semantics under `mpcabi/detail` may change between releases.
