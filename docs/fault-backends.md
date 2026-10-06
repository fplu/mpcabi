# Fault mapping backends

On Linux, `mpcabi` uses the `userfaultfd` raw-pointer heap fault backend by default. The `signal` backend remains available as an explicit fallback. On Windows, `mpcabi` uses a vectored-exception backend.

## `signal`

The `signal` backend installs `SIGSEGV` and `SIGBUS` handlers with `sigaction` and `SA_SIGINFO`.
The handler reads the fault address and asks the shared resolver whether the address belongs to a registered heap window.

This is an opt-in fallback backend. It runs the resolver from the POSIX signal handler, including the OS mapping call that attaches a committed segment. That is not a strict async-signal-safe POSIX model. Use it for tests, demos, or deployments that accept this tradeoff. Linux production builds should prefer the default `userfaultfd` backend. Production code that requires signal safety should not select `signal`; use `userfaultfd`, Windows VEH, or eager segment mapping instead. The handler path still avoids C++ allocation and C++ locks.

## `userfaultfd`

The `userfaultfd` backend is Linux-specific and is the default Linux backend. Each guard creates one userfaultfd object, registers the heap windows visible at guard creation, and runs a service thread that maps committed segments on page-fault messages. `ServerHeap` and `ClientHeap` construct their guard after heap registration. Raw `SharedHeap` users should create `FaultMappingGuard` only after creating or opening the heap.

If the kernel or policy rejects `userfaultfd`, the guard reports `installed() == false`. The build still succeeds. Select `-DMPCABI_LINUX_FAULT_BACKEND=signal` only when an explicit fallback is acceptable for the deployment.

A userfaultfd event that cannot be resolved to a committed heap segment is treated as a fatal process error. The service thread aborts the process instead of waking an unresolved page, because that would re-fault the blocked thread and can hang the process.

## Windows VEH

The Windows backend installs a vectored exception handler. On access violation, it checks for a registered heap window and maps the committed shared-memory range when possible. Non-heap faults continue normal exception search.

## Shared resolver

All fault-mapping backends call the same resolver:

```text
fault address
    -> registered heap window lookup
    -> segment index computation
    -> committed segment check
    -> fixed-address shared-memory mapping
```

The resolver is separate from the allocator. TLSF manages blocks inside committed segments; the heap container owns mapping, commitment, and fault resolution.

## Lock-free registry caveats

The fault registry lookup, probe, and mapping-state transitions use atomics and do not take `LocalMutex`, `SharedPriorityMutexRef`, condition variables, or events.

It still has lifecycle constraints:

```text
- a heap must not be destroyed while another thread may fault inside its window;
- a registered control block must stay mapped until the heap is unregistered;
- unregistering a heap is a non-fault-path operation;
- shared-memory object lifetime and unlink policy remain outside this registry.
```

Lock-free does not mean lifetime-free.
