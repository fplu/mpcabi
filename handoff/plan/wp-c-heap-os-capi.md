# Work package WP-C: shared heap, fault mapping, OS layer and C API

Branch `wpc-heap-os` in the worktree named in your prompt, created from the merged WP-A result. Another agent
rewrites the RPC transport (include/mpcabi/rpc/**, src/rpc/**, rpc tests) at the same time: do not edit those
files. Your files: include/mpcabi/heap/**, src/heap/**, include/mpcabi/os/** and src/os/** (except what WP-A
created for the transport: liveness, wait word, name builders — fix bugs there if you must, minimal diff),
include/mpcabi/c_api/**, src/c_api/**, tests/test_heap*.cpp, tests/test_os.cpp, tests/test_c_abi_contract.cpp,
the heap/fault parts of tests/test_negative.cpp, tests/multiprocess_peer.cpp and tests/test_multiprocess.cpp
(coordinate by keeping your edits to heap/fault-mapping functions and test cases in those two files).

Read: `../findings-wpc.md` (56 findings with verifier evidence), `../rpc-redesign.md` decisions D9, D12, D15,
section 9 (heap owner death) and 10 (limits), `../decisions-and-open-issues.md`, `../linux-baseline.txt`,
`../style-guide.md`.

## How to treat each finding

- [confirmed]: fix it.
- [refuted]: read the refutation. If it was refuted only because "heap participants are trusted", decision D9
  still applies: mpcabi validates its OWN metadata read from shared memory (control block geometry, segment
  records, allocator headers and free lists, window bounds before MAP_FIXED), so fix it as internal-metadata
  validation (bounded, cheap; snapshot then validate). If refuted on the facts, skip it and say so.
- [unverified]: verify against the code first; fix if real, otherwise report why not.

## Required outcomes (beyond the findings)

1. Linux userfaultfd backend works for unprivileged users: retry with UFFD_USER_MODE_ONLY (Linux >= 5.11) when
   the plain call fails with EPERM; window reserved without accounting surprises (MAP_NORESERVE); the three tests
   that fail as root today pass as root AND as a normal user; skips are visible (dedicated exit code mapped with
   SKIP_RETURN_CODE, and an environment switch MPCABI_REQUIRE_FAULT_BACKEND=1 that turns a skip into a failure).
2. Lazily mapped segments never read private zero pages: one mapping authority per segment (resolver and
   refreshMappings coordinate), concurrent first touch safe, segments created after open reachable through the
   fault path, Windows placeholders split/released correctly, POSIX window close does not destroy foreign
   mappings.
3. C API (D12): one `mpcabi_status` enum returned by every C function (distinct codes: ok, invalid_argument,
   invalid_name, timeout, exhausted, os_error, protocol_mismatch, abandoned, closed, remote_error, runtime_error),
   `mpcabi_last_error_code()`/`mpcabi_last_error_message()` kept, consistent names (`mpcabi_heap_create`,
   `mpcabi_heap_open`, `mpcabi_heap_close` (handle only) vs explicit owner semantics documented in the header),
   `mpcabi_version()`, `mpcabi_protocol_version()`, query functions for limits (max name length, segment size
   limits). C handles install the fault-mapping guard exactly like ServerHeap/ClientHeap and fail cleanly when the
   backend is unavailable. Export/calling-convention macros `MPCABI_API`/`MPCABI_CALL` defined (empty for static
   builds; WP-D wires dllexport). Headers compile as C99 (add a .c test translation unit compiled with
   -std=c99 -pedantic -Werror / MSVC /TC, linked into the contract test). Contract test checks every enum value and
   function signature and that the handle type is incomplete.
4. Heap API (D15): malloc/calloc return nullptr on failure (last error set), never throw; free never throws;
   owner-only growth and the one-allocation-per-segment limit documented and queryable
   (`maxAllocationBytes()`); free of a pointer in a segment created after open works; heap layout version bumped,
   segment count and name size stored in the control block and validated on open with named errors; payload
   alignment honoured (DefaultAlignment on every platform); name length limits account for derived suffixes.
5. Object permissions (D14): heap create/open accept the same namespace/permission options as the transport.

## Gates

Windows gate (Debug + Release + Linux cross-compile), Linux gate as normal user AND as root
(`-u root`) with GCC and Clang, both backends. All suites pass in all of them, with no silent skips on the
userfaultfd backend when run as root. Report: findings fixed / skipped (with reason) as a table, changes by file,
tests added, gate summaries, commits.
