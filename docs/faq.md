# Frequently asked questions

## Is mpcabi a network RPC library?

<!-- test: MultiprocessRpc.CallsAcrossProcesses -->

No. It calls functions in another process on the same machine, through shared memory, and the arguments travel as
their bytes, without a serialization format ([architecture](concepts/architecture.md)).

## How does mpcabi differ from Boost.Interprocess or an RPC over a socket?

<!-- test: MultiprocessSharedHeap.ExchangesRawPointersAllocatedByBothProcesses -->

Boost.Interprocess gives processes shared memory and synchronization objects, but no calls; mpcabi calls functions, and
its heap keeps plain `T*` where Boost.Interprocess uses offset pointers
([why a fixed address](concepts/payload-model.md#why-a-fixed-address)). A socket RPC serializes each call into a
message and can reach another machine; mpcabi stays on one machine and copies arguments as their bytes through shared
memory, while data in its heap does not travel ([payload model](concepts/payload-model.md)).

## Is mpcabi a sandbox?

<!-- test: RpcTraits.PointerArgumentsArriveRaw -->

No. It forwards values and pointers as the caller passed them, and a peer that writes into the shared objects can
break the connection or corrupt a shared heap ([trust model](../SECURITY.md#trust-model)).

## Who can connect to my server?

<!-- test: RpcConnections.ServerObjectsTakeTheConfiguredAccess -->

Any process that can open the endpoint's objects, without authentication. By default that is a process of the same
user on Linux (mode 0600), and on Windows a process of the same session, console or Remote Desktop, that the
creator's default DACL admits ([permissions](guides/permissions.md)).

## Can I use mpcabi from C or Python?

<!-- test: CAbiContract.TheHeadersWorkFromC99 -->

The shared heap, the last error and the version have a C99 API. Calls need C++: a C facade, a shared library around a
C++ `Client`, serves C programs and Python's ctypes
([shared libraries](guides/shared-libraries.md#build-a-c-facade-and-load-it-from-c-and-ctypes)).

## Can a 32-bit process call a 64-bit process?

<!-- test: TransportControlBlock.RejectsAnotherProtocolVersionOrDataModel -->

No. Configure refuses a 32-bit target, so mpcabi runs only in 64-bit processes
([platforms](reference/platforms.md#operating-systems-architectures-and-compilers)). As a second guard, connect and heap
open refuse a peer whose pointer and `size_t` sizes or alignments differ from their own.

## Can one client serve several threads?

<!-- test: RpcThreads.EachClientThreadKeepsAServerThreadOfItsOwn -->

Yes. Every member function of `Client` is thread-safe, `close()` included, and each thread that calls gets a server
thread of its own, so the calls run at once ([threading](concepts/threading.md#thread-map)).

## What happens when the server dies?

<!-- test: TransportMultiprocess.BlockedCallFailsWhenTheServerIsKilledAndNotReaped -->

Calls in progress fail with `TransportError` (`Closed`), at once on Windows and on Linux within
`ConnectOptions::livenessPeriod`, one second by default; their outcome is unknown
([sharp bit 5](sharp-bits.md#5-a-transporterror-during-a-call-leaves-the-outcome-unknown)). Later calls fail at once.

## Why is the first call slower?

<!-- test: TransportCalls.EachClientThreadGetsItsOwnServerThread -->

A thread's first call on a connection sets up its link: the server creates the link's shared memory and starts a server
thread for it. The thread's later calls reuse both ([threading](concepts/threading.md#links-lifetime-and-limit)).

## How much shared memory does a connection use?

<!-- test: TransportLayout.ComputedSizesMatchThePlan -->

With the default limits and stack, 41536 bytes for the connection, and 264576 bytes for each link, one per client
thread that calls and per server thread that calls back. Every object takes its full size when it is created
([limits](reference/limits.md#memory-per-link)).

## Can the server call the client?

<!-- test: RpcCallbacks.KeptPointerRunsOnACallbackThreadInFiringOrder -->

Yes, through callbacks: the client registers a handler, and the server calls the pointer that it receives, during a
call of that client or later from any thread ([callbacks](guides/callbacks.md)).

## Must both processes use the same version and limits?

<!-- test: TransportConnect.WireValueMismatchFailsTheConnect -->

Yes: the same minor release, built with the same limits. Connect and heap open refuse a different protocol, heap
layout or limit and name it ([compatibility](reference/compatibility.md)).

## Does mpcabi install signal or exception handlers?

<!-- test: SharedHeapFaultMapping.ReleaseKeepsANewerHandler -->

Only for shared heaps. The first heap that a process creates or opens installs the process-wide
[fault backend](concepts/fault-mapping.md#the-backends-and-choosing-one): a vectored exception handler on Windows, and on
Linux a userfaultfd service thread or, with the signal backend, a SIGSEGV handler. The handlers serve only faults on
heap memory and pass every other fault on. The backend goes once no heap or `FaultMappingGuard` holds it, except a
SIGSEGV handler that another handler replaced, which stays in that one's chain
([heap lifetime](concepts/fault-mapping.md#heap-lifetime)). Calls install none, and on POSIX mpcabi's own threads block
asynchronous signals ([library threads](concepts/threading.md#library-threads)).

## Does mpcabi work in containers?

<!-- test: MultiprocessSharedHeap.UserfaultfdBlockedBySeccompFailsCleanly -->

Yes. Processes in different containers need one `/dev/shm` between them, which Docker shares through its `--ipc`
options. Docker gives a container 64 MB of `/dev/shm` by default, and its default seccomp profile refuses
userfaultfd, so build mpcabi with the signal backend there ([troubleshooting](troubleshooting.md#fault-backend)).

## How fast is a call?

On the machine of the README, an empty call takes about 7 microseconds on Windows and 60 on Linux under WSL2, and eight
threads with a connection each make about 527000 calls per second on Windows ([performance](../README.md#performance)).
