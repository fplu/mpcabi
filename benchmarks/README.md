# Benchmarks

`mpcabi_rpc_benchmark` times calls between two processes; `mpcabi_wait_word_benchmark` times the wake of a sleeping
process, which every call and reply goes through.

## Cases

`mpcabi_rpc_benchmark` starts a copy of itself as the server and times each case in the client, so every number
includes the process boundary. The server's call stacks hold 64 KiB, the size the 0.17.2 measurements used.

| Case | What the client does |
|---|---|
| `noop()`, `add(int, int)` | calls a function pointer that `Client::get()` returned |
| copy in *N* | copies *N* bytes into the call (`ManualCall::pushArray()`); the server sums them |
| copy out *N* | reserves *N* bytes in the call (`ManualCall::pushOutput()`); the server fills them and mpcabi copies them back |
| shared heap *N* | passes a pointer to *N* bytes of the shared heap; the server sums them where they are |
| call + nested callback | calls a server function that calls the client's callback once |
| connect + disconnect | connects a new `Client` and closes it |
| *N* sessions in parallel | calls `add` from *N* threads, each through a `Client` of its own |
| *N* threads on one connection | calls `add` from *N* threads through one `Client` |
| first call on a new thread | makes the first call of a new thread, which sets up the thread's link |
| (reference) cases | does the same work in its own process, without mpcabi |

`mpcabi_wait_word_benchmark` starts a copy of itself that answers each ping on one shared word with a pong on another:
in each round, each process wakes the other once and sleeps once. It runs once per wake mode of `SharedWaitWord`;
Linux ignores the mode.

## Build and run

<!-- illustrative -->
```shell
cmake -S . -B build/bench -G Ninja -DCMAKE_BUILD_TYPE=Release -DMPCABI_BUILD_BENCHMARKS=ON
cmake --build build/bench --target mpcabi_rpc_benchmark mpcabi_wait_word_benchmark
./build/bench/bin/mpcabi_rpc_benchmark --json rpc.json
./build/bench/bin/mpcabi_wait_word_benchmark
```

`--quick` shortens each case of `mpcabi_rpc_benchmark` from 1.5 s to 0.15 s, and `--rounds <count>` sets the rounds of
`mpcabi_wait_word_benchmark`, 5000 by default.

## Results

The [Performance](../README.md#performance) section of the README gives seven cases and names the machine. The other
cases follow, from the same runs, in mean microseconds per call, or in calls per second where the case says so.

| Case | Windows 0.17.2 | Windows 0.1.0 | Linux 0.17.2 | Linux 0.1.0 | Linux 0.1.0, userfaultfd |
|---|---:|---:|---:|---:|---:|
| in-process call (reference), calls/s | 657701333 | 887326406 | 605098336 | 797919382 | 731511902 |
| copy in 64 B | 15101.54 | 11.00 | 1159.71 | 59.63 | 60.31 |
| copy in 1 KiB | 15310.43 | 11.85 | 1167.35 | 60.85 | 60.09 |
| copy in 16 KiB | 15171.84 | 18.51 | 1164.15 | 65.58 | 62.19 |
| copy out 64 B | 15503.46 | 10.88 | 1163.73 | 57.85 | 56.01 |
| copy out 1 KiB | 15466.31 | 10.37 | 1170.09 | 62.28 | 60.00 |
| copy out 16 KiB | 15499.14 | 13.42 | 1169.54 | 60.90 | 60.69 |
| copy out 32 KiB | 15433.69 | 15.16 | 1166.57 | 67.47 | 63.75 |
| in-process sum 4 KiB (reference) | 1.59 | 1.06 | 2.16 | 1.80 | 1.13 |
| shared heap 4 KiB | 15282.03 | 12.67 | 1171.28 | 58.50 | 60.67 |
| in-process sum 64 KiB (reference) | 25.71 | 16.65 | 37.16 | 28.35 | 16.84 |
| shared heap 64 KiB | 15394.56 | 29.91 | 1168.23 | 65.79 | 67.78 |
| in-process sum 1 MiB (reference) | 401.27 | 253.59 | 625.35 | 474.16 | 272.68 |
| shared heap 1 MiB | 15393.41 | 268.22 | 1172.97 | 178.35 | 170.58 |
| in-process sum 16 MiB (reference) | 6150.98 | 3984.02 | 9557.45 | 7699.43 | 3877.12 |
| 1 sessions in parallel, add(), calls/s | 68 | 97935 | 856 | 16669 | 17042 |
| 2 sessions in parallel, add(), calls/s | 164 | 159840 | 1701 | 31941 | 32479 |
| 4 sessions in parallel, add(), calls/s | 389 | 307371 | 3364 | 59864 | 61016 |
| 1 threads on one connection, add(), calls/s | - | 94308 | - | 16980 | 17047 |
| 2 threads on one connection, add(), calls/s | - | 160746 | - | 32279 | 32072 |
| 4 threads on one connection, add(), calls/s | - | 310027 | - | 57529 | 60860 |
| 8 threads on one connection, add(), calls/s | - | 527515 | - | 570932 | 515653 |
| first call on a new thread | - | 169.38 | - | 503.11 | 498.80 |

A dash marks a case that 0.17.2 did not measure. Wait word round trips, in mean microseconds:

| Mode | Windows | Linux |
|---|---:|---:|
| `SingleSleeper` | 6.20 | 55.78 |
| `Broadcast` | 23.70 | 51.66 |

## Method

- A case warms up for a tenth of its time, then takes samples for 1.5 s, at least 20 of them, or 5 for the sum cases,
  connect + disconnect and first calls. A sample times one call, or 1000 in-process calls.
- The mean and the percentiles that the programs print are those of the samples; calls per second divide the calls
  by the time of all samples.
- A parallel case counts the calls of all its threads, from the start of the first thread to the end of the last.
- The wait word benchmark times 5000 rounds after 200 warm-up rounds.
- Each column is one run of each program, built for Release, with no build or test running on the machine.
