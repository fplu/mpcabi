# Frequently asked questions

## Is mpcabi a network RPC library?

<!-- test: MultiprocessRpc.CallsAcrossProcesses -->

No. It calls functions in another process on the same machine, through shared memory, and the arguments travel as
their bytes, without a serialization format ([architecture](concepts/architecture.md)).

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

No. mpcabi builds for x86-64 only, and peers of different data models refuse each other at connect
([platforms](reference/platforms.md)).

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

## Does mpcabi work in containers?

<!-- test: MultiprocessSharedHeap.UserfaultfdBlockedBySeccompFailsCleanly -->

Yes. Processes in different containers need one `/dev/shm` between them, which Docker shares through its `--ipc`
options. Docker gives a container 64 MB of `/dev/shm` by default, and its default seccomp profile refuses
userfaultfd, so build mpcabi with the signal backend there ([troubleshooting](troubleshooting.md#fault-backend)).

## How fast is a call?

On the machine of the README, an empty call takes about 7 microseconds on Windows and 60 on Linux under WSL2, and eight
threads with a connection each make about 527000 calls per second on Windows ([performance](../README.md#performance)).
