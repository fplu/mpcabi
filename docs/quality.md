# Quality gates

`mpcabi` keeps local quality gates in CMake. The project does not require CI to use them.

## Build and tests

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

Additional presets are provided for `release`, `clang`, `userfaultfd`, `signal`, `asan-ubsan`, and `coverage`. The default Linux fault backend is `userfaultfd`; the `signal` preset exercises the explicit fallback backend.

The test suite is split per library target: `os`, `thread`, `rpc`, and `heap`.
Use CTest labels to run one layer:

```sh
ctest --test-dir build/dev -L heap --output-on-failure
```

## Formatting

The repository contains `.clang-format` and CMake targets:

```sh
cmake --build build/dev --target check-format
cmake --build build/dev --target format
```

`check-format` requires `clang-format` to be installed. It fails closed when the executable is unavailable.

## clang-tidy

The repository contains `.clang-tidy` and a CMake target:

```sh
cmake --build build/dev --target check-tidy
```

`check-tidy` requires `clang-tidy` and a configured build directory with `compile_commands.json`. It fails closed when the executable is unavailable.

## Warnings

Strict compiler warnings are always enabled and always treated as errors.
There is no CMake option to disable this policy in the project build.


## Coverage

Coverage instrumentation is opt-in and limited to GCC/Clang:

```sh
cmake --preset coverage
cmake --build --preset coverage
ctest --preset coverage
```

The build emits compiler coverage data next to object files. Render reports with the local `gcov` or `llvm-cov` workflow used by the project consuming `mpcabi`.

## MISRA-oriented development

The implementation uses small layers, explicit ownership, bounded per-call/shared-memory structures where practical, and documented OS wrappers. This is not a formal MISRA C++:2023 compliance claim. A formal claim still requires a configured checker, deviation handling, and tool evidence in the consuming environment.
