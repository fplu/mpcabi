# Contributing

Build changes with warnings-as-errors and run the complete test suite before submitting them.

Linux baseline:

```bash
cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug -DMPCABI_FORCE_GTEST_SHIM=ON -DMPCABI_LINUX_FAULT_BACKEND=signal
cmake --build build/debug -j
ctest --test-dir build/debug --output-on-failure --timeout 120
```

For synchronization, transport, listener, shared-heap, or callback-lifetime changes, read
`docs/synchronization.md` first and preserve its state-machine, wake-up, and lock-order invariants. Add a regression test
for every fixed race or deadlock. Tests that use processes or threads must remain externally bounded by CTest timeouts.

Before a release, validate GCC and Clang Debug/Release on Linux, the signal backend, sanitizer jobs, MSVC Debug/Release on
Windows, repeated Release multiprocess tests, installation, and an independent `find_package(mpcabi CONFIG REQUIRED)`
consumer.
