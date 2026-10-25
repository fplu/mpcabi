# Platforms

## Operating systems, architectures and compilers

mpcabi builds on Windows with MSVC or clang-cl and on Linux with GCC or Clang, for x86-64. Configure stops on another
system, on MinGW and for a 32-bit target; `MPCABI_ALLOW_UNTESTED_ARCHITECTURE=ON` accepts another 64-bit target, with a
warning. CI builds and tests with:

| Compiler | Version | System |
|---|---|---|
| MSVC | 14.44 | Windows Server 2022 |
| clang-cl | that of the runner image | Windows Server 2022 |
| GCC | 13.3 | Ubuntu 24.04 |
| Clang | 18.1 | Ubuntu 24.04 |
| GCC | 13, from gcc-toolset-13 | Rocky Linux 8 |

## Minimum versions

| Component | Minimum | Needed for |
|---|---|---|
| CMake | 3.25 | configuring mpcabi, and its presets |
| C++ | C++17 | mpcabi and its C++ headers; configure checks no compiler version |
| C | C99 | `<mpcabi/c_api.h>` in C |
| Windows | 10 version 1803 | shared heaps, which need `VirtualAlloc2`, `MapViewOfFile3` and `UnmapViewOfFile2` |
| glibc | 2.28, the oldest that CI tests | before 2.34, `shm_open` is in `librt`, which mpcabi then links |
| Linux | 5.11 | userfaultfd in a process without `CAP_SYS_PTRACE` while `vm.unprivileged_userfaultfd` is 0 ([fault mapping](../concepts/fault-mapping.md#the-backends-and-choosing-one)) |
| Doxygen | 1.9.8 | the API reference |
| Python | 3.12, which uv provides | the Python tests of the C facade |

## Fault backends

Windows maps a heap segment on first touch with a vectored exception handler; Linux with userfaultfd or a SIGSEGV hook,
as `MPCABI_LINUX_FAULT_BACKEND` chooses at build time ([fault mapping](../concepts/fault-mapping.md)).

## Windows and Linux differences

| Topic | Windows | Linux | Details |
|---|---|---|---|
| Object names | kernel objects in the `Local\` namespace of the creator's session, or in `Global\` | `/dev/shm/<name>`, one namespace | [permissions](../guides/permissions.md#choose-the-namespace) |
| Default access | the creator's default DACL; an SDDL string sets another | mode 0600; `posixMode` sets another | [permissions](../guides/permissions.md) |
| Object lifetime | while a process holds a handle; the name goes with the object | the name stays until a process removes it, also after a crash | [architecture](../concepts/architecture.md#shared-objects) |
| Memory of an object | committed in full when created | allocated in full with `posix_fallocate` when created | [architecture](../concepts/architecture.md#memory-per-connection-and-per-link) |
| Sleeping on a shared word | an auto-reset event per word | a futex | [synchronization](../internals/synchronization.md#actors) |
| Peer death | seen at once: the dead peer's liveness mutex is abandoned | seen within `livenessPeriod`, 1 s by default: the peer's lock is free | [threading](../concepts/threading.md#liveness) |
| Heap base alignment | 64 KiB | the page size | [shared heap](../guides/shared-heap.md#create-the-heap-in-the-owner) |
| Signals | n/a | library threads block all but SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP and SIGSYS | [threading](../concepts/threading.md#library-threads) |
| `fork()` | n/a | a child without exec cannot use its parent's connections | [sharp bit 17](../sharp-bits.md#17-fork-without-exec-while-connected-is-not-supported) |
| Loader lock | a close or stop in `DllMain` or a DLL's static destructor can wait forever | n/a | [sharp bit 16](../sharp-bits.md#16-close-clients-and-destroy-servers-outside-dllmain-dll-static-destructors-and-handler-locks) |
