# Compatibility

## Version numbers

mpcabi follows [Semantic Versioning 2.0.0](https://semver.org/spec/v2.0.0.html) with major version 0:

| Release | May change |
| --- | --- |
| Minor (0.y.0) | The C++ API, the C API, the shared-library ABI, the wire protocol and the heap layout |
| Patch (0.y.z) | None of these |

The Compatibility paragraph of each minor release in the [CHANGELOG](../../CHANGELOG.md) names what changed.

0.1.0 is the first public release. The private releases before it, up to 0.17.2, carry higher numbers; the
[migration guide](../migration.md) covers moving from them.

`find_package(mpcabi 0.1)` finds 0.1.x and no other minor release, and on Linux the soname of a shared mpcabi,
`libmpcabi.so.0.1`, names the minor release too.

## Checks at run time

Give every process that connects to another, or opens the same heap, the same minor release and the same limits.
mpcabi checks what can differ:

- `connect()` fails with `TransportError` (`ProtocolMismatch`) when the wire protocol version (5 in this release), the
  data model or a limit that connect compares differs ([limits](limits.md#build-time-limits),
  [troubleshooting](../troubleshooting.md#protocol-mismatch));
- opening a heap fails with `HeapError` (`ProtocolMismatch`), or `mpcabi_status_protocol_mismatch`, when its layout
  version (3 in this release), the data model or a limit that heap open compares differs
  ([troubleshooting](../troubleshooting.md#heap-layout)).

To check the shared library that a program loads at run time, compare `mpcabi_version()` with
`MPCABI_VERSION_NUMBER`, or the fields of `mpcabi::version()` with the `MPCABI_VERSION_*` macros, of the headers that
the program was compiled with ([library version](c-api.md#library-version)).

## Error codes

Error codes keep their names and values in every later release, and no value goes to another code; new codes may
appear ([errors](errors.md#error-contract)).

## Not covered

Any release may change:

- names in a `detail` namespace or a `detail/` directory;
- the text of messages;
- option structs initialized by position: set their fields one by one;
- names that clash with yours after `using namespace` of an mpcabi namespace;
- behavior that no page and no header comment states;
- bugs, and behavior that a security fix removes.

## Deprecation

An item added after 0.1.0 names the release that added it with `\since` in the API reference. A name that has a
replacement stays for one minor release, marked with `[[deprecated("use X")]]` in C++, `\deprecated` in the API
reference and a Deprecated line in the CHANGELOG, and goes in the next minor release.
