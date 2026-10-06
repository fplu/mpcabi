# Changelog

## 0.17.2

- Make the registered/unregistered vector-math callback test functions behavior-distinct so MSVC Release identical COMDAT folding (`/OPT:ICF`) cannot collapse them to one function address.
- Scope-suppress MSVC C4324 around intentionally aligned shared synchronization wire objects so `/W4 /WX` remains enabled without rejecting required ABI padding.
- Fix the Windows PowerShell validation script parser around `$LASTEXITCODE:` interpolation.
- Move `SharedStack` payload storage out of the native call stack so nested/reentrant RPC remains safe on Windows' ~1 MiB default thread stacks; preserve deep-copy semantics.
- Keep malformed-wire regression test `WireMessage` payloads off the native test stack.

Publication and synchronization hardening release.

### Fixed

- prevent allocation failure inside the C heap handle helper from terminating through a `noexcept` boundary;
- retain RPC frame-parent records only for incoming requests, preventing return/failure records from accumulating;
- make the C++17 stack deserialization fallback defined for supported fallback types while using compiler bit-cast support when available;
- require forward iterators for the two-pass `CallWriter::pushRange` API;
- add explicit channel close state so blocked producers/consumers wake and RPC waits fail when a peer closes;
- drain messages queued before close, preserving final RPC returns during teardown;
- make `Creating -> Accepted` listener publication conditional and discard unadvertised workers when cancellation/shutdown wins the race;
- retry shared synchronization initialization ownership after a failed initializer rolls back to `Uninitialized`;
- move server worker destruction and joins outside `sessionsMutex_`;
- ignore direct double-free defensively rather than reinserting a free block;
- remove the hard-coded 4096-block invariant-check limit and derive the traversal bound from segment size.

### Documentation and release engineering

- document the intended raw-pointer fallback of `CallbackCall::resolveBuffer()` and its trust requirement;
- add a normative synchronization/shutdown model;
- add security and contribution guidance;
- make compiled package libraries explicitly static and position-independent;
- add Linux GCC/Clang, sanitizer, signal-backend, and Windows MSVC CI gates;
- add a Windows full-validation script and installed-package consumer gate.
