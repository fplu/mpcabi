# Documentation plan (draft)

Models copied:
- README: the layout used by fmt, spdlog, nlohmann/json, cpp-httplib (pitch, example, features, platforms,
  integration, docs links, license).
- docs/: Diataxis (tutorial / how-to / reference / explanation), as used by Django, NumPy, Canonical.
- "Sharp bits" page: JAX "The Sharp Bits" (numbered gotchas, each with the trap and the fix in code).
- Troubleshooting: symptom -> cause -> fix tables (Docker, Kubernetes docs).
- CHANGELOG: Keep a Changelog 1.1.0 + Semantic Versioning.
- CONTRIBUTING / SECURITY: GitHub community-health templates.
- API reference: Doxygen generated from the headers (`MPCABI_BUILD_DOCS`, target `mpcabi_docs`).

## Files

README.md                         overview, minimal example, features, platform table, integration, links
CHANGELOG.md                      Keep a Changelog
CONTRIBUTING.md                   dev setup per OS, build/test, style, PR checklist, concurrency-change rules
SECURITY.md                       supported versions, private reporting, threat model summary
docs/README.md                    documentation home (start here / guides / concepts / reference / internals)
docs/getting-started.md           tutorial: build, first server + client, run, add a buffer, add a callback
docs/sharp-bits.md                gotchas with trap/fix code
docs/troubleshooting.md           symptom -> cause -> fix
docs/guides/wrap-a-c-api.md       (from remote-c-abi.md)
docs/guides/pass-buffers.md       values, copied buffers, copy-back, manual stack calls, custom traits
docs/guides/shared-heap.md        copy-free payloads, ServerHeap/ClientHeap, C heap API
docs/guides/callbacks.md          registering, guards, local/remote pairs, pointer arguments
docs/guides/cmake-integration.md  find_package, FetchContent, add_subdirectory, options
docs/concepts/architecture.md     layers, endpoints, sessions, ownership, lifetimes
docs/concepts/payload-model.md    copied vs copy-free, why fixed addresses
docs/concepts/fault-mapping.md    lazy segment mapping, backends, choosing one
docs/reference/api.md             header map, main types, error types, link to Doxygen
docs/reference/c-api.md           C functions, status codes, last-error codes
docs/reference/cmake.md           options, targets, presets
docs/reference/limits.md          compile-time limits and runtime defaults
docs/reference/platforms.md       OS/compiler/backend matrix
docs/internals/synchronization.md contributor-facing concurrency and shutdown model
docs/internals/testing.md         test layout, labels, multiprocess harness
docs/internals/tooling.md         format, tidy, warnings, coverage, sanitizers
docs/internals/releasing.md       release checklist

examples/minimal/                 compiled server.cpp + client.cpp matching the README snippet, run by CTest
