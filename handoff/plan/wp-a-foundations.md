# Work package 1 (WP-A): foundations

You work in the git worktree named in your prompt (a copy of mpcabi 0.17.2, branch wp1-foundations). Commit there
in small, buildable steps with clear messages (no attribution trailers). Touch no
other directory except your own build directories.

Read first: `../rpc-redesign.md` (the spec, v3; sections 0, 2.1, 3.1, 3.3, 5.3, 9, 10 matter here) and
`../decisions-and-open-issues.md`. This package builds the foundations; the transport rewrite (WP-B) and the
heap/OS fixes (WP-C) come later and will consume what you build. Do not start them.

Style: match the existing code (Allman braces, 4-space indent, `const` parameters, explicit casts, `noexcept` where
it holds). Comments only where they say something the code does not (no "Returns the X" restatements, no file
`\brief Declares...` boilerplate in new files). Warnings are errors on MSVC /W4 and GCC/Clang -Wall -Wextra
-Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wold-style-cast.

## A. Configuration (spec section 10)

1. CMake cache variables for every option in the section 10 table (validated: integer in range, clear
   FATAL_ERROR). `configure_file` generates `${PROJECT_BINARY_DIR}/include/mpcabi/config_values.hpp` with
   `MPCABI_CONFIGURED_<X>` for each option and `MPCABI_CONFIG_NAMESPACE` = `cfg_<12 hex chars of a hash of the
   layout-relevant values>`. Add that include directory to every target (BUILD_INTERFACE) and install the generated
   header next to the others.
2. `include/mpcabi/config.hpp`: includes config_values.hpp; for each option: if `MPCABI_X` is defined and differs
   -> `#error "MPCABI_X differs from the value mpcabi was built with (MPCABI_CONFIGURED_X); reconfigure mpcabi
   instead of defining it"`; else define `MPCABI_X` from the configured value. static_assert the ranges. On MSVC
   emit `#pragma detect_mismatch("mpcabi_config", "<namespace token>")`.
3. Wrap the declarations of the os, thread, heap, detail and c-api-internal C++ code in
   `inline namespace MPCABI_CONFIG_NAMESPACE` (inside `mpcabi::...`). Leave the rpc headers alone except what is
   needed to compile (WP-B rewrites them); add a macro pair `MPCABI_BEGIN_NAMESPACE / MPCABI_END_NAMESPACE` if it
   keeps this readable. C functions keep C linkage and are unaffected.
4. Existing constants (`mpcabi::MaxFunctionCount`, heap limits, `os::MaxObjectNameBytes`...) are defined from the
   macros. Raise the defaults to the new values ONLY where the containing objects stay small on the native stack;
   otherwise move the table to the heap first (FunctionCollection entries, TypeRegistry entries, SharedHeap
   segment arrays, fault registry). The existing suites must pass with the new defaults.
5. Tests: a consumer configured with `-DMPCABI_MAX_FUNCTION_COUNT=8` (separate CMake configure in a test, like the
   installed-package consumer) proves the option takes effect; a compile-fail test (try_compile or a CTest that
   runs the compiler and expects failure) proves the #error; the default build binds and dispatches 256 functions.

## B. Synchronization primitives (spec section 9)

1. `mpcabi::thread::SharedWaitWord` (new header `include/mpcabi/thread/wait_word.hpp`): a 32-bit atomic in shared
   memory plus `wait(word, seen, deadline-or-infinite) -> bool`, `wakeOne`, `wakeAll`.
   Linux: FUTEX_WAIT_BITSET on the shared word with FUTEX_BITSET_MATCH_ANY and an absolute CLOCK_MONOTONIC deadline,
   looping on EINTR/EAGAIN; no FUTEX_PRIVATE_FLAG; SYS_futex_time64 when time_t is 64-bit on a 32-bit ABI;
   static_assert is_always_lock_free and alignment. `#error` on non-Linux POSIX.
   Windows: a named auto-reset event whose name the owner derives from (object name, role); `SharedWaitWordRef`
   opens the event once and keeps the handle; wait re-checks the word before blocking; spurious returns are allowed
   (callers loop). Document eventcount use (seen = load; scan; wait(seen)).
2. `SharedMutexWord` / `SharedMutexRef`: `[[nodiscard]] LockResult lock() noexcept` with
   `LockResult{Acquired, OwnerDied, Poisoned}`, `unlock() noexcept`, `markConsistent() noexcept` (after a
   successful recovery), `poison() noexcept`, and a guard type that exposes the result. POSIX: robust,
   process-shared, non-PI unless MPCABI_POSIX_PRIORITY_INHERITANCE=1 (fall back on ENOTSUP). EOWNERDEAD ->
   OwnerDied (caller decides markConsistent or poison); ENOTRECOVERABLE -> Poisoned. Windows: named kernel mutex
   opened once by the Ref; WAIT_ABANDONED -> OwnerDied; a poisoned flag in the shared word -> Poisoned.
   Never re-initialize a published mutex.
3. Switch the shared heap to the new mutex: keep one Ref per SharedHeap for its lifetime (no per-call open). On
   OwnerDied run the allocator invariant check over the bounded segment set: pass -> markConsistent and continue;
   fail -> poison. On Poisoned: malloc/calloc fail and free is a no-op, and both set the last error (code Abandoned,
   add it to LastErrorCode and to the C error enum). Do not throw from free or any noexcept path.
4. The old `SharedPriorityMutex*`, `SharedConditionVariable*` and `SharedEvent*` are still used by the current
   listener/channel/runtime, which WP-B replaces. Move them under `mpcabi::thread::legacy` (or detail), keep them
   compiling for those callers, and do not expose them from `<mpcabi/thread.hpp>`. Add the missing
   `#include <unistd.h>` so the POSIX legacy waits really use CLOCK_MONOTONIC.
5. `LocalMutex`: priority inheritance optional (same macro) with fallback; never fails on PI refusal.

## C. Peer liveness primitives (spec section 5.3), `include/mpcabi/os/liveness.hpp` + platform sources

- `LivenessToken` (owner side, held for a connection's lifetime by one thread/process):
  Linux: an `F_OFD_SETLK` write lock on byte `role` (0 or 1) of a given file descriptor (the connection control
  block fd; O_CLOEXEC). Windows: a named mutex created and owned (acquired) by the calling thread; it is released
  on destruction (the owning thread must destroy it; document that).
- `PeerWatch` (observer side): Linux: probes the peer's byte with `F_OFD_GETLK` (`isAlive()`); additionally, if
  given a pid and both processes have the same `/proc/self/ns/pid` inode, a pidfd (pidfd_open) usable with poll.
  Windows: opens the peer's named liveness mutex; `waitHandle()` returns a handle that WaitForMultipleObjects
  reports as WAIT_ABANDONED when the peer process died; `isAlive()` is a zero-timeout check (re-acquire and
  release immediately on success).
- Helper for watcher threads: `waitForDoorbellOrPeer(SharedWaitWordRef&, seen, PeerWatch&, Duration period)`:
  Windows blocks on {doorbell event, peer mutex} without a period; Linux waits on the futex with the period and
  then probes.
- Process identity helper for diagnostics: pid, pid-namespace inode (Linux), process start token.

## D. OS shared memory changes needed by the transport (keep the heap working)

- Name builders that fail on overflow (no silent truncation anywhere for object names: fix
  `copyDerivedSharedSyncName`, the StaticString-based `localName`/`normalizeName` paths).
- `SharedMemory::createNew` / `openExisting` options: Windows object namespace (Local default, Global optional),
  optional security (POSIX mode bits; Windows SDDL string), Linux `posix_fallocate` at creation (fail cleanly when
  /dev/shm is full), option to keep or close the fd after mmap (default close; the transport keeps it only for the
  control block), `unlinkName()` to remove the name while keeping the mapping (POSIX shm_unlink; Windows no-op).
- Windows: stop embedding the size in the object name; open maps the whole section and the caller validates the
  size from its own header (document; heap and channel callers updated accordingly).

## E. Tests (tests/test_thread.cpp, tests/test_os.cpp, plus a small child-process helper if needed)

- wait word: wake, timeout, wakeAll wakes N threads, cross-process wake (child process).
- robust mutex: child killed while holding it -> next lock returns OwnerDied (both OSes); after markConsistent the
  mutex works; after poison every lock returns Poisoned.
- heap: a child killed inside a heap critical section (use a test hook to hold the lock) -> the next malloc either
  succeeds after recovery or returns nullptr with last error Abandoned; free never terminates.
- liveness: alive while the owner holds the token; dead after the owner process is killed even if the parent has
  not reaped it (Linux zombie case); Windows abandoned-mutex detection; works with the token held by a thread that
  then exits (Windows: document that the owner thread must not exit early).
- names: overflow fails with a clear error; no truncation.
- configuration tests from section A.

## F. Gates (all must pass before you report)

Windows: `pwsh -NoProfile -File <scratchpad>/tools/gate.ps1 -Source <your tree> -Name wpa -Configs Debug,Release -Linux`
(MSVC /W4 /WX Debug + Release with every CTest suite, then a clang 21 cross-compile of both Linux backends).
Linux (real execution): `wsl.exe -d Ubuntu-26.04 -u user -- bash <scratchpad as /mnt/c/...>/tools/linux-gate.sh <your
tree as /mnt/c/...> wpa gcc,clang` (GCC 15 and Clang 21, both backends, Debug, all CTest suites). The Linux baseline
of 0.17.2 has known failures listed in `../linux-baseline.txt`; do not make anything worse, and fix the ones in your
scope.

Report: changes by file, tests added, gate summaries (Windows and Linux), commits, and anything left undone.
