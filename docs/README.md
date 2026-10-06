# Documentation

- [Architecture](architecture.md): layers, sessions, and ownership
- [Synchronization and shutdown](synchronization.md): actors, locks, state machines, closure, and review invariants
- [Callbacks](callbacks.md): registration, lifetime, and pointer arguments
- [Manual stack calls](manual-stack-calls.md): explicit argument encoding
- [Payload transfer](payload-transfer.md): values, stack copies, traits, and shared pointers
- [Remote C ABI](remote-c-abi.md): turning a local C ABI into a minimal remote facade
- [Shared heap](shared-heap.md): fixed-address ownership and growth
- [Fault backends](fault-backends.md): Linux and Windows mapping behavior
- [Testing](testing.md): targets, labels, and multiprocess coverage
- [Quality gates](quality.md): format, tidy, warnings, and coverage

Public contracts live in the installed headers. These pages only explain behavior that is difficult to infer from declarations.
