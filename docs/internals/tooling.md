# Tooling

## Format and tidy

| Target | Does | Needs |
|---|---|---|
| `format` | formats the C and C++ files of `include/`, `src/`, `tests/`, `examples/` and `benchmarks/`, except `tests/gtest_shim/` | clang-format |
| `check-format` | fails on a file that `format` would change, and names it | clang-format 18.1.8 |
| `check-tidy` | runs clang-tidy with `.clang-tidy` on every translation unit of `src/`, `tests/`, `examples/` and `benchmarks/`, in parallel | clang-tidy 19, and `compile_commands.json` from a Ninja or Makefiles generator |

`check-format` and `check-tidy` fail when their tool is missing. The workflow preset `lint-signal` runs both,
`lint-userfaultfd` runs `check-tidy`, and `msvc-tidy` runs it with Visual Studio's clang-tidy. A `NOLINT` names its
check and its reason.

## Warnings

MSVC and clang-cl build mpcabi's targets with `/W4 /permissive- /Zc:__cplusplus /EHsc`, and cl adds
`/Zc:preprocessor`. GCC and Clang use `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow`, and for C++
`-Wnon-virtual-dtor -Wold-style-cast -Woverloaded-virtual`. `MPCABI_WARNINGS_AS_ERRORS`, on at top level, makes them
errors. `scripts/ci/check-headers.sh` fails on a header of `include/` that uses `thread_local`, or calls `min(` or
`max(` without parentheses around the name, which the macros of `<windows.h>` break.

## Coverage

`MPCABI_ENABLE_COVERAGE` builds with `--coverage -O0 -g`, on GCC and Clang only, and with the development targets adds
`coverage`, which runs the tests; gcov or llvm-cov reads the data that they leave next to the object files. The
`coverage` preset is a CI leg.

## Sanitizers

`MPCABI_SANITIZE` passes its value to `-fsanitize=` for every target, and with `undefined` a report fails the test;
MSVC is refused. The `asan-ubsan-userfaultfd` and `asan-ubsan-signal` presets use AddressSanitizer and
UndefinedBehaviorSanitizer, the second with `ASAN_OPTIONS=allow_user_segv_handler=1` for the SIGSEGV hook. `tsan` uses
ThreadSanitizer with the signal backend and leaves out the `heap` tests; `scripts/run-linux-full-tests.sh` runs it
under `setarch -R`, because the ThreadSanitizer of LLVM 18 handles at most 30 bits of address randomization. What the
tests change in these builds: [testing](testing.md#sanitizers).

## Benchmarks

`MPCABI_BUILD_BENCHMARKS` builds `mpcabi_rpc_benchmark` and `mpcabi_wait_word_benchmark`, which no test runs;
[benchmarks/README.md](../../benchmarks/README.md) gives their cases, commands and results.

## Documentation checks

`uv run scripts/check_docs.py` checks the Markdown pages, the sources, the scripts and the workflows, and CTest runs it
as `mpcabi_docs_check`. Each fenced block of a page follows one marker line:

| Marker | The block |
|---|---|
| `<!-- snippet: <path>#<region> -->` | equals the lines between two `//! [region]` or `#! [region]` lines of a compiled file, dedented; the whole file without `#<region>`, lines a to b with `#L<a>-L<b>`; `--write` copies them in |
| `<!-- run: ci -->` | holds commands that a workflow of `.github/workflows/` runs, with `$LEG` replaced by each leg of its job; a final ` &` does not count |
| `<!-- message -->` | quotes a message: each part of 8 or more characters between `<placeholders>` occurs in a string literal under `include/` or `src/`, as must the backticked headings of `troubleshooting.md` and `sharp-bits.md` |
| `<!-- diagram -->`, `<!-- illustrative -->` | is not checked: a picture, or code that nothing can compile or run |

The checker also fails when:

- the tables of `limits.md` and `errors.md` differ from `cmake/Config.cmake`, `tests/docs/defaults.cpp` and the C
  enums, or `c-api.md` leaves out a C function, `cmake.md` and `limits.md` a cache option, or `api.md` and `c-api.md` a
  header;
- a test marker, `test: Suite.Name` in an HTML comment, names no test, or a README feature, a sharp bit or a
  how-to-corrupt entry has none;
- a page of the trust model's list lacks its link to `SECURITY.md#trust-model`, no chain of links leads from
  `docs/README.md` to a page under `docs/`, or a relative link or its anchor does not resolve, which lychee checks
  offline;
- a file holds a character outside ASCII or a word or dash of its `STYLE` list, or a Markdown line outside code and
  tables passes 120 columns;
- a sentence of 12 or more words appears in two Markdown files.

The checker lists sentences about the page and other wording to review without failing; `--review` adds the comments
that may only restate the next declaration.

With `MPCABI_BUILD_DOCS`, `mpcabi_docs` fails on any Doxygen warning, and `mpcabi_docs_triage` writes the public
declarations that have no comment to `<build>/docs/triage-warnings.log`. The CI docs job runs:

<!-- run: ci -->
```bash
cmake -S . -B build/docs -G Ninja -DMPCABI_BUILD_DOCS=ON
cmake --build build/docs --target mpcabi_docs mpcabi_doc_snippet_tests mpcabi_doc_c_snippet_tests
ctest --test-dir build/docs -L docs --output-on-failure
```
