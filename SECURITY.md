# Security policy

`mpcabi` is a local shared-memory IPC library. Its transport is not an authentication or sandbox boundary by itself.
Applications are responsible for deciding which local processes may discover/open endpoint and shared-memory names and
for applying OS-level access controls appropriate to their threat model.

## Supported release

Security fixes are applied to the current release line. Reports should identify the affected version, operating system,
compiler, and a minimal reproducer when possible.

## Reporting

Do not publish a suspected vulnerability with exploit details before the maintainer has had a reasonable opportunity to
triage it. Use the repository's private security-reporting mechanism when available.

## Trust boundaries

- Wire metadata, counts, offsets, and peer-originated payloads must be treated as untrusted and range-checked before use.
- Raw pointer values are not validated merely by crossing the RPC boundary. `CallbackCall::resolveBuffer()` may
  intentionally fall back to a raw pointer when no copy was attached; callers may use that only for memory already known
  to be valid locally (for example, a fixed-address shared heap).
- Fixed-address heap pointers are meaningful only after both processes successfully map the same heap at the negotiated
  address.
- Shared-memory object names and permissions determine which local processes can participate; do not expose sensitive
  endpoints with permissive OS ACLs.
- Protocol compatibility is strict. Peers with a different `ProtocolVersion` must not communicate.

See `docs/synchronization.md` for the concurrency and shutdown invariants relevant to availability and deadlock safety.
