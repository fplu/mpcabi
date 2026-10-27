# Contributing

Report a bug, propose a feature or ask a question through the
[issue forms](https://github.com/fplu/mpcabi/issues/new/choose); report a vulnerability as [SECURITY.md](SECURITY.md)
says, never in an issue.

## Set up

- Windows: Visual Studio 2022 17.14 with the Desktop development with C++ workload, which brings MSVC 14.44, CMake and
  Ninja, and its C++ Clang tools for clang-cl and clang-tidy 19; PowerShell 7.3 or later.
- Linux: Ubuntu 24.04 with `g++-13`, `clang-18`, `clang-tidy-19`, `libgtest-dev`, `ninja-build`, `pkgconf` and CMake
  3.25 or later.
- Both: [uv](https://docs.astral.sh/uv/), clang-format 18.1.8 (`uv tool install clang-format==18.1.8`), and Doxygen
  1.9.8 or later for the API reference. Python tools run through uv only.

## Build and test

For a first change, one workflow preset configures, builds and tests in `build/<preset>`:
`cmake --workflow --preset gcc-debug-userfaultfd` on Linux, and `cmake --workflow --preset msvc-debug-static` on
Windows, in a shell with the x64 tools of Visual Studio ([getting started](docs/getting-started.md#set-up)).

CI runs its legs, most of them [workflow presets](docs/reference/cmake.md#presets), through scripts that run locally too:

<!-- run: ci -->
```bash
scripts/run-linux-full-tests.sh gcc-debug-userfaultfd
scripts/run-linux-full-tests.sh clang-release-signal
cmake --workflow --preset lint-signal
```

<!-- run: ci -->
```powershell
./scripts/run-windows-full-tests.ps1 -Legs static
```

A pull request runs every leg. Before you open one, run the legs of the systems you have, with both Linux fault backends
when you change the heap or fault mapping. Run each suite once: no test needs a repeat to catch a race
([testing](docs/internals/testing.md)).

## Rules for changes

- A change to the transport, the wait words, the heap lock or callback lifetimes follows
  [synchronization](docs/internals/synchronization.md): answer its review checklist in the pull request, and add a test
  that reproduces, within its CTest timeout, each race or deadlock that the change fixes.
- A change to the wire format raises `ProtocolVersion` in `include/mpcabi/version.hpp`, and one to the heap layout
  `HeapLayoutVersion` in `include/mpcabi/heap/limits.hpp`; both get a line in the Compatibility paragraph of the
  CHANGELOG ([compatibility](docs/reference/compatibility.md)).
- A change to the public API documents it in its header, updates in the same commit the pages that state the behavior,
  and adds a CHANGELOG line under `[Unreleased]`.
- A new message is lower case without a final period, and names the object: the endpoint, heap, function or option, and
  for a failed system call the call and its error number.

## Code and comment style

- C++17, and C99 for C files. Run the `format` target; `check-format`, `check-tidy` and the warnings, which are errors,
  pass ([tooling](docs/internals/tooling.md)).
- Convert addresses and pointers, copy object bytes, build fixed-capacity strings and compute deadlines with the helpers
  in `include/mpcabi/detail/`.
- A comment says what the code cannot: why, preconditions, ownership, units, thread safety and failures. No comment
  restates a name, no warning appears in a second place, and no sentence talks about its own page or file.
- Write short present-tense sentences in American English with ASCII punctuation, without hedges or slogans;
  `scripts/check_docs.py` rejects filler words and dashes.

## Documentation

- Pages live under `docs/`: the start pages, `guides/` for tasks, `concepts/` for reasons, `reference/` for facts and
  `internals/` for contributors. Each fact has one page, which the others link, and `docs/README.md` leads to every page.
- Code on a page comes from a file that CI compiles and runs, such as those of `examples/` and `tests/docs/`, and each
  block follows a marker line ([documentation checks](docs/internals/tooling.md#documentation-checks)).
- `uv run scripts/check_docs.py` passes, and the API reference builds without a warning.

## Pull requests

Keep a pull request to one change, in commits with an imperative subject that each build and pass. Say what changed and
why, which tests cover it and, for a synchronization change, the answers to the checklist; the
[pull request template](.github/pull_request_template.md) lists the rest. Releases follow
[how to release mpcabi](docs/internals/releasing.md).
