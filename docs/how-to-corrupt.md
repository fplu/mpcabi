# How to corrupt a shared heap or break a connection

Connections and shared heaps live in named shared memory and kernel objects. A process that can open them for writing
can change them without calling mpcabi, and the operating system can remove them. The
[trust model](../SECURITY.md#trust-model) states what mpcabi checks.

## Writing into heap or connection memory

<!-- test: SharedHeapValidation.FreeListCycleRetiresTheHeap -->
<!-- test: TransportValidation.UnknownMailboxBitsBreakTheLink -->

Every process that opens a heap can write all of it: the blocks, and the allocator's header in front of each block.
Connection memory holds the headers and the data of the messages in flight.

**Effect.** A write before a block reaches its header, and a write past its end reaches the header of the next block.
`malloc`, `calloc` and `free` check each header that they read, and a damaged one retires the heap for every process.
A damaged message header closes its link; the connection serves on, and the thread's next call sets up a new link.
Damaged data, in a block or in a message, goes unnoticed.

**Detection.** The call that met the damage reports `ProtocolMismatch`: a heap call through its last error,
`shared heap metadata failed validation: ...`, and a call on a link through a `TransportError` that names the link and
the field. After a retirement, every heap call in any process reports `Abandoned`
([errors](reference/errors.md#what-to-do-per-code)). `ServerStats::brokenLinks` counts the broken links of a server.

**Prevention.** Keep every write inside the bytes you allocated, and let only accounts you trust open the objects
([permissions](guides/permissions.md)).

## Removing names that are in use

<!-- test: Os.SharedMemoryUnlinkNameKeepsTheMapping -->
<!-- test: TransportCalls.LinkAndControlBlockNamesAreUnlinkedAfterAttach -->

Linux only. On Windows a named object exists while any process holds a handle to it
([kernel objects](https://learn.microsoft.com/en-us/windows/win32/sysinfo/kernel-objects)), so no process can remove a
name in use. On Linux each object is a file in `/dev/shm`. A server's listener keeps the name `<endpoint>.l`, while the
control block and the links of a connection lose their names once both processes opened them; a heap keeps
`<name>.heap.control` and `<name>.heap.segment.<index>`. `rm` and
[`shm_unlink(3)`](https://man7.org/linux/man-pages/man3/shm_open.3.html) remove them, and so does systemd-logind: when
the last login session of a user ends, logind removes all POSIX shared memory of that user unless `RemoveIPC=no` is
set; root and system users are exempt
([logind.conf(5)](https://www.freedesktop.org/software/systemd/man/latest/logind.conf.html)).

**Effect.** Processes that mapped the object keep using it. Opening the name fails from then on, and creating it again
makes a new, distinct object ([`shm_open(3)`](https://man7.org/linux/man-pages/man3/shm_open.3.html)): clients can no
longer connect to the endpoint, a new server can start there unseen by the old one, and no process can open the heap.
A process that has not mapped a segment whose name is gone cannot map it: `malloc`, `calloc` and `refresh()` fail with
`OsError`, and so does `free` of a block in that segment, while a touch of the segment ends the process with SIGSEGV.

**Detection.** The names are missing from `ls /dev/shm`. Connect and heap open fail as for an endpoint or heap that
does not exist, with `shm_open open failed: No such file or directory (errno 2)`
([connect](troubleshooting.md#connect-timeout), [heap open](troubleshooting.md#heap-open-failed)).

**Prevention.** Remove names only when no process uses them, for example after a crash. Run long-lived servers and heap
owners under a system account (`useradd --system`), or set `RemoveIPC=no` in `/etc/systemd/logind.conf`, as
[PostgreSQL advises](https://www.postgresql.org/docs/current/kernel-resources.html) for its own shared memory.

## Shrinking a shared memory object

<!-- test: Os.SharedMemoryCreationThatCannotBeBackedFailsCleanly -->

Linux only, since Windows sections cannot shrink. A process that can open an object for writing can shrink it with
[`ftruncate(2)`](https://man7.org/linux/man-pages/man2/ftruncate.2.html).

**Effect.** A process that touches a page past the new end receives SIGBUS
([mmap(2)](https://man7.org/linux/man-pages/man2/mmap.2.html)), which ends it unless it handles SIGBUS; mpcabi does
not. mpcabi allocates every page of an object when it creates it, so a full `/dev/shm` makes the creation fail instead
of raising SIGBUS later.

**Detection.** The process ends with SIGBUS (a shell reports `Bus error`), and `ls -l /dev/shm` shows the smaller size.

**Prevention.** Let only accounts you trust open the objects; mpcabi creates them with mode 0600 by default
([permissions](guides/permissions.md)).

## Killing a process inside a heap operation

<!-- test: SharedHeapRecovery.HandlesAProcessKilledInsideAHeapCriticalSection -->
<!-- test: SharedHeapRecovery.CouldNotVerifyRetiresWithItsOwnMessage -->

The heap lock is a `PTHREAD_MUTEX_ROBUST` mutex on Linux and a mutex object on Windows, so the next process that takes
it learns that the previous owner died.

**Effect.** That process checks the allocator in every segment, mapping those that it has not mapped. If the check
passes, the heap goes on. If it fails, or a segment cannot be mapped, the heap is retired for good: `malloc` and
`calloc` return null and `free` frees nothing. Blocks that the dead process allocated stay allocated until a live
process frees them.

**Detection.** The process that ran the check gets `Abandoned` in its last error, with
`shared heap retired: a process died inside a heap operation and left the allocator inconsistent`, or
`shared heap retired: could not verify segment <index> after a lock owner died: <os message>`; every later call in any
process reports `Abandoned` ([errors](reference/errors.md#what-to-do-per-code)).

**Prevention.** Stop processes that use a heap through your own shutdown path instead of killing them
([shutdown](guides/shutdown.md)). After a retirement, create a new heap ([shared heap](guides/shared-heap.md)).

## Forking a process that uses mpcabi

<!-- test: TransportMultiprocess.ForkChildCannotUseTheParentsConnection -->
<!-- test: Liveness.OwnerDeathReleasesTheTokenThoughAForkedChildKeepsTheObject -->

A child that [`fork(2)`](https://man7.org/linux/man-pages/man2/fork.2.html) creates has one thread, the one that called
`fork`, so none of mpcabi's threads run in it.

**Effect.** The parent's connections and servers are unusable in the child: their calls and `run()` fail there, and
closing, stopping or destroying them there leaves the parent's objects alone. The child's copies of the parent's
liveness locks are closed, so the parent's peers still see the parent die. A heap is not usable in the child either: with
the userfaultfd backend, the child's heap windows lose their registration, so a segment that the parent had not mapped
reads as zeros in the child, and what the child writes there reaches no other process.

**Detection.** A call in the child fails with `TransportError` (`Closed`)
([sharp bit 17](sharp-bits.md#17-fork-without-exec-while-connected-is-not-supported)).

**Prevention.** Fork before you connect or open a heap, or call `exec` in the child at once
([`posix_spawn(3)`](https://man7.org/linux/man-pages/man3/posix_spawn.3.html) does both).

## Mapping other memory into a heap window

<!-- test: Os.VirtualAddressWindowReserveAtRejectsOccupiedAddress -->
<!-- test: SharedHeap.ClientHeapRejectsAlreadyOccupiedFixedAddress -->

A heap has the same address in every process. Each process that opens it first reserves the heap's address range, and
the open fails if part of the range is in use (`MAP_FIXED_NOREPLACE` on Linux, a placeholder reservation on Windows).
Connections map their objects where the system chooses, so one made before the heap was opened can lie in its range.

**Effect.** On Linux, a later `mmap` with `MAP_FIXED` into that range replaces the heap pages there without an error
([mmap(2)](https://man7.org/linux/man-pages/man2/mmap.2.html)). That process then reads and writes other memory where
it expects heap blocks, and the writes of its peers no longer reach it.

**Detection.** Opening the heap fails when the range is in use
([troubleshooting](troubleshooting.md#heap-window-in-use)). A replaced range reports nothing: data written by peers is
missing in that process.

**Prevention.** Open heaps before you connect ([sharp bit 15](sharp-bits.md#15-open-a-heap-before-you-connect)). In
your own code use `MAP_FIXED_NOREPLACE`, which fails instead of replacing, rather than `MAP_FIXED`.

## Mixing builds

<!-- test: TransportConnect.WireValueMismatchFailsTheConnect -->
<!-- test: SharedHeapLayout.OpenNamesTheMismatchedLimit -->

The modules of one process, or processes that work together, come from different mpcabi releases or use different
limits, or one process holds two copies of mpcabi.

**Effect.** mpcabi refuses the mismatches it can see:

- a file that defines a limit macro with a value other than the one mpcabi was built with stops with `#error`;
- object files built with different limits do not link together, because every C++ declaration of mpcabi sits in a
  namespace that depends on the limits; MSVC also reports an `mpcabi_config` mismatch (LNK2038);
- connect refuses another protocol version or data model and the wire limits that differ, naming the option, and heap
  open refuses another layout version, data model or limit
  ([compatibility](reference/compatibility.md#checks-at-run-time)).

It cannot see the rest. Peers built with different `MPCABI_MAX_FRAME_DEPTH` fail only when a call nests deeper than one
of them allows. Two copies of mpcabi in one process, such as a static mpcabi linked into two shared libraries, each keep
their own last error, thread links and fault backend
([shared libraries](guides/shared-libraries.md#keep-one-mpcabi-per-process)).

**Detection.** The build, the link, the connect or the heap open fails ([build](troubleshooting.md#build),
[connect](troubleshooting.md#protocol-mismatch), [heap open](troubleshooting.md#heap-layout)).

**Prevention.** Build every module of a process, and every process that connects or shares a heap, from one mpcabi
release configured with the same limits ([limits](reference/limits.md)), and link mpcabi into one module per process.

## Freeing a block twice or with the wrong allocator

<!-- test: SharedHeap.DirectDoubleFreeDoesNotCorruptAllocator -->
<!-- test: SharedHeapValidation.DoubleFreeIsDetectedInTheSimpleCase -->

The heap's `free` takes a pointer that this heap's `malloc` or `calloc` returned and that nobody freed since.

**Effect.** `free` ignores a pointer outside the heap's segments, one without a block header in front of it, and a
second `free` of a block that nobody allocated again. Any other pointer into the heap is undefined behavior: a second
`free` after the block was allocated again releases memory that its new owner uses. `std::free` or `delete` on a heap
block is undefined behavior too.

**Detection.** `free` sets the last error to `InvalidArgument` for a pointer that it ignores, such as
`shared heap free: the block is free already`, and the C `mpcabi_heap_free` returns `mpcabi_status_invalid_argument`.

**Prevention.** Give each block one owner that frees it once, through the heap that allocated it.

## Report a missing entry

If you find another way to corrupt a heap or break a connection from outside the API,
[open an issue](https://github.com/fplu/mpcabi/issues). If it lets a peer make mpcabi read or write out of bounds,
report it privately as [SECURITY.md](../SECURITY.md#reporting-a-vulnerability) describes.
