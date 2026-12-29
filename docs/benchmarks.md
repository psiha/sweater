# The benchmark suite

`sweater_benchmarks` has the cases that thread pools are usually compared on, written only with sweater's
own calls. It measures the implementation that the build selects. Read [Measuring and testing](measuring.md)
before you draw conclusions from its numbers.

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DSWEATER_BENCHMARKS=ON
cmake --build build --target sweater_benchmarks
build/benchmark/sweater_benchmarks                                      # the default sizes
build/benchmark/sweater_benchmarks --size large                         # the sizes of published comparisons
build/benchmark/sweater_benchmarks --only fib,fire_roundtrip --runs 15 --threads 8
build/benchmark/sweater_benchmarks --list
```

`--size smoke` runs tiny sizes, checks that every case computes the right answer, and is a test of `ctest`;
its times mean nothing. `--threads` works on the generic pool only, and with libuv the cases that fire
items are skipped, because that shop needs a loop for them. Each case runs once unmeasured and then `--runs`
times. The table has the median, the minimum and the range, `(max - min) / median`; a large range means that
something else ran on the machine.

| Case                                                 | What it measures                                                                                                       |
|------------------------------------------------------|------------------------------------------------------------------------------------------------------------------------|
| `fib`                                                | a nested spread of two for each call, with almost no work: the cost of a nested spread; n = 30 and 35 (large: also 39) |
| `skynet`                                             | ten nested spreads for each level, 10^7 leaves (large: 10^8)                                                           |
| `nqueens`                                            | backtracking: nested spreads of uneven size; 12 queens (large: 14)                                                     |
| `matmul`                                             | matrix multiplication by halving, with real work in the leaves; 1024 rows (large: also 2048)                           |
| `tree_coarse`, `tree_empty`                          | trees of 512 leaves of 100 us, and of 4096 empty leaves                                                                |
| `loop_1us`, `loop_empty`                             | a loop of 1024 iterations of 1 us, and one of an empty iteration for each thread                                       |
| `loop_triad`                                         | a loop limited by memory (`a = b + 3c`) over 1, 16 and 256 MiB                                                         |
| `fire_to_start`, `fire_roundtrip`                    | a fired item: the time until it starts, and until the caller sees that it is done                                      |
| `fire_to_start_cold`, `fire_roundtrip_cold`          | the same after 5 ms without work, when the pool sleeps                                                                 |
| `dispatch_roundtrip`                                 | `dispatch()` and `get()`                                                                                               |
| `dispatch_lite_roundtrip`, `dispatch_slot_roundtrip` | the same with `dispatch_lite()`, and with a slot on the caller's stack                                                 |
| `idle_burst`                                         | 64 items of 1 us fired at a sleeping pool                                                                              |

`fib`, `skynet`, `nqueens` and `matmul` are defined as in
[tzcnt/runtime-benchmarks](https://github.com/tzcnt/runtime-benchmarks), and `skynet` comes from
[atemerev/skynet](https://github.com/atemerev/skynet). No source is shared with them.

## Several processes at once

`sweater_processes_benchmark` is built with `PSI_SWEATER_CPU_SHARING` or `PSI_SWEATER_MACHINE_LOAD_LIMIT`.
It runs loops in 1, 2, 4 and 8 processes at once, without [a limit](tuning.md#processes-that-share-the-cpus)
and with each that was built. It prints the loops per second of all processes, the CPU time for a loop, and
the time of the slowest loop in a hundred. Other load on the machine disturbs it even more than the suite.
