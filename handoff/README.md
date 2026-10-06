# Handoff: mpcabi 0.18 production-readiness work

State as of 2026-10-06 ~14:45 (Europe/Paris). Written so the work can resume on another machine, by a person or
by a new Claude Code session that has none of the previous conversation.

## 1. What was asked

The owner's request for this repository (mpcabi 0.17.2):

- Make the documentation good by following industry-standard documentation: a getting-started guide, a minimal
  compiled example, a "sharp bits" page (as in JAX), guides, reference, changelog, contributing, security.
- Make sure all tests pass (Windows and Linux). Installing missing tools is allowed.
- Make it production ready.
- Ask before fixing flaws found in the code or the API (all questions so far are answered: see
  `plan/decisions.md`).
- Remove obvious AI-written content from docs and code comments (`plan/style-guide.md`, `tools/ai_tells.py`).

Working preferences stated by the owner:

- No stress testing: run each test suite once, small iteration counts.
- Python tooling goes through `uv`, never anaconda.
- Deliver the final result as uncommitted changes in this repo (the owner commits); this handoff itself is meant
  to be committed.

## 2. Where things stand

| Item | State |
|---|---|
| Baseline build/test, Windows (MSVC 2022, Debug+Release) | done: 9/9 suites pass, warning-free at /W4 /WX |
| Baseline Linux (WSL2 Ubuntu 26.04, GCC 15, Clang 21) | done: 9/9 as a normal user, but the userfaultfd tests skip silently; as root 3 tests fail (see `baselines/linux-baseline.txt`) |
| Baseline benchmark | done: ~15 ms per call on Windows, ~1.4 ms on Linux (`baselines/`) |
| Quality gates | `check-format` fails on 44 files (clang-format 18); `check-tidy` cannot pass on any platform |
| Code/API review (14 reviewers + adversarial verification) | done; findings split per work package in `review/` |
| Redesign spec, critiqued by 3 independent reviewers | done: `plan/spec-v3.md` (critique in `review/spec-critique.md`) |
| Owner decisions | all recorded in `plan/decisions.md` and spec section 0 |
| WP-A foundations | done: 15 commits as patches in `wip/wp-a-foundations/`; Windows gate (MSVC Debug+Release, 11/11 suites, Linux cross-compile) and Linux gate (GCC+Clang, both backends, 11/11 as normal user) pass; as root only the 3 known baseline userfaultfd failures remain (WP-C scope). See section 8 |
| WP-B1 transport, WP-C heap/OS/C API | briefs written (`plan/wp-b1-transport.md`, `plan/wp-c-heap-os-capi.md`), not started |
| WP-B2 public RPC API, WP-D shared libs + build/CI, WP-E examples + docs | briefs not written yet (outlines in section 4) |

Nothing has been applied to the library sources in this repository yet. The only additions are `benchmarks/`
(the benchmark program, part of the deliverable) and this `handoff/` folder.

## 3. Key decisions (summary; details in `plan/decisions.md` and `plan/spec-v3.md` section 0)

- Compile-time limits become CMake options with larger defaults (functions 256, callbacks 64/64/256, heap
  segments 256, heaps per process 64, names 127 chars, nesting 64), fixed when mpcabi is built and guarded against
  mismatched builds.
- Shared memory per link sized at runtime; only used bytes copied.
- No polling anywhere. Calls stay synchronous: the caller blocks until the reply and runs nested callbacks on its
  own thread; no per-call timeout; the wait ends early only when the peer dies or the connection closes.
- One server thread per client thread (true 1:1 pairing), extended to async callbacks (one client thread per
  firing server thread). Callbacks can be stored and fired later.
- `get<T>()` trampolines never shared between bindings.
- Shared libraries are a supported target (mpcabi itself and C-ABI facades).
- Sync primitives rewritten; SharedConditionVariable and SharedEvent removed from the public API.
- Trust: mpcabi is a transport. It validates its own metadata from shared memory, never user payloads or pointers.
  No implicit copies of any pointer (`const char*` included). The fixed-address shared heap (same pointer value in
  every process) is the zero-copy path.
- API cleanup (hidden internals, `mpcabi::rpc` namespace, no 0.x shims, `[[nodiscard]]`, version query);
  noexcept function-pointer types never throw; one C `mpcabi_status` enum; heap malloc/calloc return nullptr.
- Server additions: connection hooks, per-call signature fingerprint, connect waits for the server, object
  permissions.
- Fix all confirmed review findings within the trust model.

## 4. Work packages (order matters)

1. **WP-A foundations** (`plan/wp-a-foundations.md`): config system, SharedWaitWord, robust SharedMutex, peer
   liveness primitives, non-truncating names, shared-memory options, heap on the new mutex. Patches in `wip/`.
2. **WP-B1 transport** (`plan/wp-b1-transport.md`) and **WP-C heap/OS/fault mapping/C API**
   (`plan/wp-c-heap-os-capi.md`), in parallel on separate branches; both start from WP-A.
3. **WP-B2 public RPC API** (brief to write): `mpcabi::rpc::Client`/`Server` with options, trampoline pool
   (thin thunks sized by MPCABI_MAX_FUNCTION_COUNT), noexcept error policy, signature fingerprint,
   `ManualCall(Client&)`, callbacks (per-type immortal stub tables, FIFO reuse, release hooks, onDisconnect, copy-back,
   unregister semantics, async routing), connection hooks, ThreadOptions, stats, hidden internals, removal of old
   API; migrate tests, examples and the benchmark. Inputs: spec sections 4-8 and 13, `review/findings-wpb.md`.
4. **WP-D shared libraries + build/CI/packaging** (brief to write): export macros, BUILD_SHARED_LIBS, facade DLL
   example loaded from C and Python ctypes; fix the items in `review/findings-wpd.md` (vendoring safety, presets,
   CI jobs incl. format/tidy and userfaultfd sysctl, version single source, package compatibility, gtest
   compatibility, labels/timeouts...); make `check-format` and `check-tidy` pass.
5. **WP-E examples + documentation** (brief to write): compiled minimal example used verbatim by the README,
   vector_math fixes (`review/findings-wpe.md`), docs per `plan/docs-plan.md` (getting started, sharp bits,
   troubleshooting, guides, reference, CHANGELOG in Keep a Changelog format, CONTRIBUTING, SECURITY with the trust
   statement, Doxygen API reference), removal of AI-style filler in docs and comments (`plan/style-guide.md`,
   check with `tools/ai_tells.py`).
6. **Final verification**: Windows Debug/Release static and shared, Linux GCC/Clang both backends (normal user and
   root), format, tidy, benchmark after vs `baselines/`, then copy into the repo uncommitted.

## 5. How to resume

1. Commit this handoff and `benchmarks/` on the new machine's clone.
2. Create a work branch and apply WP-A: `git switch -c wp-a && git am handoff/wip/wp-a-foundations/*.patch`.
   (Tested: the series applies cleanly on the initial commit plus `benchmarks/`.)
3. Run the gates (section 6). If they pass, review the WP-A diff against `plan/wp-a-foundations.md`; if not,
   finish WP-A first.
4. Start WP-B1 and WP-C from the WP-A result. The briefs name inputs with their scratchpad names; map them:
   `rpc-redesign.md` -> `plan/spec-v3.md`, `decisions-and-open-issues.md` -> `plan/decisions.md`,
   `findings-wp*.md` -> `review/findings-wp*.md`, `linux-baseline.txt` -> `baselines/linux-baseline.txt`,
   `style-guide.md` -> `plan/style-guide.md`, `wp1-foundations.md` -> `plan/wp-a-foundations.md`.

## 6. Tooling used (Windows host)

- Visual Studio 2022 (MSVC 14.44) with C++ clang tools; CMake 4.x; Ninja (`winget install Ninja-build.Ninja`).
- `tools/msvc-env.cmd`: runs a command inside the VS 2022 x64 environment (adds the VS Installer directory to PATH
  so vcvars finds vswhere). Adjust the VS path if needed.
- `tools/gate.ps1 -Source <tree> -Name <n> -Configs Debug,Release -Linux`: MSVC builds + CTest, then a Linux
  cross-compile with zig. Paths at the top of the script point to the old machine's temp folder: edit `$scratch`
  and `$buildRoot`. Keep build directories on short paths (MSVC fails above ~250 characters).
- Linux cross-compile: zig 0.16 (clang 21) installed with `uv venv <dir> && uv pip install --python <dir> ziglang`;
  `tools/zig-linux-toolchain.cmake` expects wrapper scripts `zig-cc.cmd`, `zig-cxx.cmd`, `zig-ar.cmd`,
  `zig-ranlib.cmd` that call `zig.exe cc|c++ -target x86_64-linux-gnu.2.31` / `ar` / `ranlib`; edit the paths.
- Real Linux runs: WSL2 Ubuntu 26.04 with `build-essential cmake ninja-build clang lld` (installed as root with
  `wsl -u root`). `tools/linux-gate.sh <tree as /mnt/c/...> <name> gcc,clang` copies the tree into the WSL home,
  builds both fault backends and runs CTest. The WSL user here was `user` (lowercase); `-u root` is needed to
  exercise userfaultfd because `vm.unprivileged_userfaultfd = 0`.
- clang-format 18.1.8 (LLVM) for `check-format`; clang-tidy 19.1.5 from VS 2022 (`VC/Tools/Llvm/x64/bin`) matches
  the VS 2022 STL (clang 18 does not, and VS 2026's STL needs clang 20+).
- Doxygen 1.18 portable (GitHub release zip) for the API reference trial.

## 7. Things learned the hard way

- A failed CMake configure caches empty flags; always delete the build directory after a configure failure.
- Windows: the 0.17.2 per-call latency (~15 ms) comes from a 1 ms polling sleep rounded up to the timer tick.
- Linux: in 0.17.2 the default userfaultfd backend refuses to start for normal users and reads zero pages when it
  does start (root) — WP-C fixes both (UFFD_USER_MODE_ONLY, one mapping authority per segment).
- The RPC review's verification was cut short by a usage limit: findings marked `[unverified]` must be checked
  against the code before fixing; `[refuted]` ones refuted only on "peers are trusted" still apply to mpcabi's own
  metadata under the trust decision.
- `gate.ps1 -Configs Debug,Release` used to receive one string under `pwsh -File`; fixed in `tools/gate.ps1`.

## 8. WP-A outcome (what the next packages inherit)

Delivered: CMake-validated limits with a generated `config_values.hpp`, `#error` on conflicting `-D`, inline
namespace `cfg_<hash>` on os/thread/heap/detail (rpc headers not yet wrapped), MSVC `detect_mismatch`; larger
defaults with big tables moved off the native stack; `SharedWaitWord` (futex on Linux); owner-death-aware
`SharedMutex` (LockResult Acquired/OwnerDied/Poisoned); heap recovery on owner death (invariant check, then keep
or poison; poisoned malloc/calloc return nullptr with last error Abandoned = 8); heap layout v2; liveness tokens
(OFD lock on Linux, owned named mutex on Windows) and `waitForDoorbellOrPeer`; shared-memory options (namespace,
SDDL, POSIX mode, posix_fallocate, keep/close fd, unlinkName); Windows object names no longer contain the size;
name builders fail instead of truncating; old primitives moved to `mpcabi::thread::legacy` (still used by the
current listener/channel until WP-B); protocol version 5 and a layout-dependent ABI marker; `docs/limits.md`.

Deviations from the brief:

1. Windows `SharedWaitWord` uses a generation-named manual-reset event per wake plus a sleeper count (one auto-reset
   event loses wake-ups with several sleepers); `wakeOne` wakes all sleepers on Windows; ~3 kernel calls per
   sleep/wake with sleepers; the struct is 16 bytes.
2. `MaxStackBytes` stays capped at 64 KiB until WP-B replaces the message layout (the old transport embeds three
   stack buffers per queued message).
3. Liveness constructors take a `SharedMemory&` (kept descriptor / name) instead of a raw descriptor.
4. The 256-function test binds everything but calls only a few functions (no stress).
5. The legacy POSIX `SharedPriorityMutex` still requires priority inheritance (it disappears in WP-B).
6. Channel/listener open with an "at least" size check; the ABI marker now catches layout mismatches.

Found during WP-A, still open (assign to WP-C unless noted):

- userfaultfd: the guard installs only if heaps are already registered; lazily mapped segments read zero pages
  (the 3 root failures); the service thread polls every 50 ms.
- Polling sleeps remain in shared-initialization waits (`os::acquireSharedInitialization`, heap
  `waitForExistingControlReady`, channel `waitUntilInitialized` — the last one goes away with WP-B).
- WP-B: `Runtime::threadState()` references into a thread_local vector can dangle when another runtime adds state on
  the same thread (removed by the WP-B per-thread aggregate).
- Signal backend still calls shm_open/mmap inside the SIGSEGV handler.
- Heap malloc still throws on exhaustion (D15, WP-C).
