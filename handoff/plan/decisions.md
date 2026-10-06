# Decisions taken by the user (2026-10-06)

1. MaxFunctionCount: compile-time configurable, default 256 (Remote get<>() binding cap follows it).
2. Other caps configurable at compile time with larger defaults:
   - callbacks: 16 types / 16 slots per type / 64 objects -> 64 / 64 / 256 (inbound bindings 64 -> 256);
     move big tables to the heap so Remote/FunctionCollection stay small on the native stack
   - shared heap: 32 segments per heap -> 256; 16 fault-mapped heaps per process -> 64 (also userfaultfd windows 16)
   - names: function names 63 chars -> 127; heap/object names 95 -> 127 (wire/shared layout; validate at open)
   - nesting depth: 32 -> 64
3. Channel shared memory sized at runtime from the server's stack size and queue depth (wire layout change,
   protocol version bump). Compile-time maxima become validation bounds only. Copy only used extents.
4. get<T>() trampolines: per-signature pool (configurable size, default 32), released on Remote close; no silent
   overwrite.

Mechanism chosen: `#ifndef MPCABI_X / #define MPCABI_X default` in a config header + CMake cache variables that add
PUBLIC/INTERFACE compile definitions (spdlog/fmt style). Shared layouts record the values and openers validate them.

5. Blocking waits everywhere (no polling sleeps). [user: "Ouch bad" -> fix + test + benchmark]
6. Thread model: SERVER THREAD PER CLIENT THREAD. A Remote shared by N client threads gets N dedicated server threads
   and links (true 1:1 pairing, parallel). Extended symmetrically: each server thread that fires async callbacks gets
   its own client-side dispatcher thread. Consequence: one message in flight per direction per link -> single-slot
   mailboxes (QueueCapacity goes away), memory ~ 4 x stackBytes per link.
7. Async callbacks must work ("they are callback, they are supposed to be called back"); add tests showing the issue.
8. Shared library: BOTH (mpcabi buildable as DLL/.so with export macros, BUILD_SHARED_LIBS honored and tested; a
   C-ABI facade built on mpcabi works as DLL/.so loaded from plain C and Python ctypes, with example + tests).
9. Sync layer: REWRITE primitives (Linux futex-based, owner-death aware, no PI requirement; Windows generation-based
   broadcast + abandoned-mutex detection).
10. Trust model (user's words): "mpcabi doesn't care about trust. It's a transport layer. It just transports. Checking
    data and ensuring validity is totally out of scope and this shall be made clear throughout the layer. It might
    provide utility to help but it is not its purpose. The only thing is that its internal layer doesn't trust the
    other, but it is not in measure to check buffers and data, it just forwards them as asked by user with associated
    risks." => validate mpcabi's own protocol/heap metadata read from shared memory; never validate user payloads;
    document this in SECURITY.md, README, every relevant page and API doc.
11. Benchmarks: honest numbers before/after (baseline captured: ~15 ms per call on Windows, 80 calls/s).
12. API cleanup (all): hide internals (wire/channel/listener/runtime/heap layout -> detail, not exposed by umbrellas);
    consistent naming (mpcabi::rpc, mpcabi::heap, ...; Rpc facade dropped or thin alias; consistent C names);
    remove 0.x shims (createOrOpenAt, DefaultOperationTimeoutMs, completeAccept, compiler-spelled callback names,
    compatibility wrappers); small additions ([[nodiscard]], optional UseTypes, ManualCall copy-back helper, runtime
    version/protocol query in C and C++).
13. C-boundary errors: noexcept decides. noexcept get<T>() pointers never throw (policy value, default zero, + last
    error); non-noexcept keep throwing; policy customizable per signature.
14. C error model: one `mpcabi_status` enum for every C function + mpcabi_last_error_message(); distinct codes for
    timeout, invalid name, exhausted, OS error, protocol mismatch.
15. C strings: NEVER copy implicitly. Every pointer is forwarded raw, callbacks included. Offer opt-in helpers only
    (e.g. ManualCall::pushCString). Sharp bit #1.
16. Server additions (all): connection hooks (onConnect/onDisconnect + current connection id), signature fingerprint
    check per call, connect waits for the listener within the handshake timeout, object permissions (Windows
    Local/Global namespace, POSIX mode).
17. Heap API: C semantics. malloc/calloc return nullptr on exhaustion (details in last error), never throw;
    owner-only growth and per-segment size limit documented and queryable.
18. Other review findings: fix ALL confirmed ones within the trust model.
19. Linux tests: the user will enable WSL (wsl --install -d Ubuntu-24.04, reboot). Reboot ends the session; tell the
    user when a safe pause point comes.
20. The user stressed: the shared heap with same-address pointers across processes is part of the transport. Raw
    pointer forwarding is meaningful because of it; large payloads go through the heap.

# Open issues found while reading (to ask the user with the review results)

- waitForReturn polls tryReceive + sleep_for(1 ms): latency floor per call (worse on Windows timer resolution).
- parkPending throws "too many pending messages" after 16 parked messages; the received message is dropped, so its
  waiting thread can hang. Concurrency limit on one Remote.
- Callback stubs resolve the session through Runtime::current() (TLS set only during dispatch): no asynchronous
  callbacks (server cannot store a callback and call it later from its own thread); a stored pointer called during
  another session's dispatch resolves against the wrong session.
- requestStop() puts a ~193 KiB WireMessage on the native stack; each call allocates + zero-fills two 193 KiB
  messages and copies 193 KiB into and out of the queue (fixed by decision 3).
- Function lookup is a linear strncmp scan per call (256 entries now).
- Static libraries only; no shared C library for FFI consumers.
- Channel: head/tail from shared memory used as indices without bounds checks; close() notifies without the queue
  mutex (possible lost wake-up).
- Tooling: check-format fails on 44 files; check-tidy cannot pass on any platform; CI runs neither.
