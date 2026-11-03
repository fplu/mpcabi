# Fault mapping

## First-touch mapping

A heap reserves its whole window in every process that opens it, and maps there the segments that exist. The owner adds
segments when `malloc` needs them, and nothing tells the other processes. The first touch of a new segment's memory in
such a process faults instead: the fault backend finds the address in a heap's window, maps the segment there and lets
the access go on. A pointer that the owner just allocated therefore works in every process at once, without a message.
`refresh()` maps the new segments ahead, and `malloc`, `calloc` and `free` map the ones they need.

A system call that touches such memory runs in the kernel, where only userfaultfd in its privileged mode serves the
fault ([sharp bit 14](../sharp-bits.md#14-system-calls-on-heap-memory-this-process-has-not-mapped-yet)). A touch of the
window outside every segment faults like a wild pointer.

## The backends and choosing one

| Backend | Platform | Serves a fault |
|---|---|---|
| Vectored exception handler | Windows | in a handler that runs first for every access violation of the process |
| userfaultfd | Linux, the default | on one service thread per process, which maps the segment and wakes the faulting thread |
| SIGSEGV hook | Linux, with `-DMPCABI_LINUX_FAULT_BACKEND=signal` | in the signal handler, passing every other SIGSEGV to the action it replaced |

A build holds one backend. userfaultfd keeps the work out of signal handlers and leaves the program's SIGSEGV handling
alone. With `vm.unprivileged_userfaultfd` at 0 and without `CAP_SYS_PTRACE`, it runs in its user-mode-only mode, from
Linux 5.11, which does not serve faults inside system calls. Build with the signal backend where userfaultfd is refused,
as by the seccomp filter of a container.

## Requirements and limits

- userfaultfd needs the kernel's userfaultfd with missing-page faults. A heap fails to open or to be created with
  `HeapError` (`OsError`) when the kernel or a seccomp filter refuses it, and under `mlockall(MCL_FUTURE)`, which fills
  every new mapping at once so that nothing faults ([troubleshooting](../troubleshooting.md#fault-backend)). Under
  strict overcommit, `vm.overcommit_memory` at 2, a window counts against the commit limit once it becomes writable, so
  a large `reservedBytes` can fail with `Exhausted`.
- The signal backend does not hook SIGBUS. Once the program sets SIGSEGV to `SIG_DFL` or `SIG_IGN` over the hook, mpcabi
  never installs it again, and a touch of an unmapped segment ends the process.
- A POSIX signal handler must not touch heap memory that this process may not have mapped yet.
- On Windows, heaps need Windows 10 version 1803 ([platforms](../reference/platforms.md#minimum-versions)).
- mpcabi's heap tests skip when the backend cannot run, or fail with `MPCABI_REQUIRE_FAULT_BACKEND=1`
  ([skip codes](../internals/testing.md#skip-codes)).

## Heap lifetime

Each heap holds a reference on the backend of its process; the first reference installs the backend, and the last
removes it, except a SIGSEGV hook that another handler replaced, which stays in that handler's chain. A
`FaultMappingGuard` holds one more reference, which keeps the backend between heaps. Closing a heap turns its segments
into inaccessible memory in that process, so a pointer into it then faults like a wild pointer, and no thread may touch
the heap while it closes.

## Owner-only growth and the allocation limit

Segments are objects that the owner names, protects and removes, so only the owner adds them, up to `maxSegments` within
`reservedBytes`. In another process, `malloc` takes room only in the segments that exist, and returns null with
`Exhausted` once they are full. Each segment is mapped on its own, at its own time in each process, so a block never
spans two: one allocation takes at most `maxAllocationBytes()`, the segment size minus 688 bytes of headers.
