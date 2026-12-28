# The benchmark suite

`sweater_benchmarks` (`benchmark/sweater_benchmarks.cpp`) holds the cases that thread pools
are usually compared on, written only with sweater's own API (`spread_the_sweat`,
`fire_and_forget`, `dispatch`). It measures whichever implementation the build selects
(`PSI_SWEATER_IMPL`, or the platform's default), so the same binary source runs on the
generic pool and on the Windows and Apple pools. Read [Measuring the pool](measuring.md)
before drawing conclusions from its numbers.

## Building and running

```
cmake -B build -DCMAKE_BUILD_TYPE=Release -DSWEATER_BENCHMARKS=ON
cmake --build build --target sweater_benchmarks
build/benchmark/sweater_benchmarks                      # the default sizes
build/benchmark/sweater_benchmarks --size large         # the sizes of the published comparisons
build/benchmark/sweater_benchmarks --only fib,fire_roundtrip --runs 15 --threads 8
build/benchmark/sweater_benchmarks --list
```

- `--size smoke` runs tiny sizes and a few runs. It checks that every case runs and computes
  the right answer (a wrong answer prints `ERROR` and makes the exit status 1), and its times
  mean nothing. `ctest` runs it as `sweater_benchmarks_smoke` where tests are enabled.
- `--threads N` limits the pool (where the implementation supports it); the table always
  shows the size of the pool that ran.
- Build in Release. The program warns when `NDEBUG` is not defined.

The Windows thread pool shop skips `fib`, `skynet`, `nqueens` and `matmul`: its
`spread_the_sweat` blocks the calling pool thread without running queued work, so deeply
nested spreads use up the pool's threads and never finish. `-DPSI_SWEATER_IMPL=generic`
runs every case.

## Reading the table

Every case is run once unmeasured, then `--runs` times (3 for smoke, 7 by default, 11 for
large). The columns are the median and the minimum of those runs and the spread,
`(max - min) / median`. A large spread means the machine was not quiet. Cases that measure
a single operation (latency) take a batch of operations per run and report the mean of the
batch per operation. Run it on an idle machine, one benchmark at a time, and state the
machine, the compiler and the load with every figure.

## Several processes at once

`sweater_processes_benchmark` (`benchmark/processes_benchmark.cpp`) is built when
`PSI_SWEATER_CPU_SHARING` or `PSI_SWEATER_MACHINE_LOAD_LIMIT` is on. It runs parallel loops
in 1, 2, 4 and 8 processes at once, each with a pool of its own, without a limit and with
those that were built. It prints the loops per second of all processes together, the CPU
time per loop, and how long the slowest loop in a hundred takes. It is even more sensitive
to other load than the suite: programs that do not limit themselves get the CPUs that a
limited loop leaves.

## The cases

| case | what it measures |
|---|---|
| `fib` | Recursive fork-join: `fib(n)` with a nested two-way spread per call, so almost no work per fork. The cost of a nested spread. n = 30, 35 (large: also 39). |
| `skynet` | Ten children per level, `10^depth` leaves (default 10^7, large 10^8). Wide fork-join with a trivial leaf. |
| `nqueens` | Backtracking, one child per legal square of the next row (n = 12, large 14). Irregular fork-join. |
| `matmul` | Blocked matrix multiplication by halving down to 32 x 32 blocks (1024, large also 2048). Fork-join with real work in the leaves. |
| `tree_coarse` | A tree of 8^3 = 512 leaves of 100 us each: what a fork costs when the work is worth it. The ideal time is 51 ms divided by the threads. |
| `tree_empty` | A tree of 16^3 = 4096 empty leaves: the fork and join cost alone, per leaf. |
| `loop_1us` | A flat parallel loop of 1024 iterations of 1 us. |
| `loop_empty` | A parallel loop of one empty iteration per thread, back to back: the price of a parallel loop itself (per spread). |
| `loop_triad` | A memory bound body (STREAM triad, `a = b + 3c`) over 1, 16 and 256 MiB: cache, last level cache and DRAM bound, with the bandwidth. |
| `fire_to_start` | One `fire_and_forget` task from the calling thread: time until it starts, back to back and after 5 ms idle (a sleeping pool). |
| `fire_roundtrip` | The same, until the calling thread sees the task done. |
| `dispatch_roundtrip` | `dispatch()` and `get()` of a future: the single task round trip with a result. |
| `dispatch_lite_roundtrip` | The same with `dispatch_lite()`: a `thrd_lite::future` and its heap slot. |
| `dispatch_slot_roundtrip` | The same with `dispatch_lite( slot, work )`: the result goes into a slot on the caller's stack, so nothing is allocated for it. |
| `idle_burst` | 64 tasks of 1 us fired at once at a pool that has been idle for 5 ms: until all have run (how fast a sleeping pool fans out). |

The definitions of `fib`, `skynet`, `nqueens` and `matmul` are those of
[tzcnt/runtime-benchmarks](https://github.com/tzcnt/runtime-benchmarks) (released into the
public domain, Unlicense); the code here is written for sweater's API and shares no source with
them. `skynet` is the benchmark of <https://github.com/atemerev/skynet>.

## Not in the suite yet

- The hop latency of `co_await shop.schedule()` (one coroutine and 64 concurrent ones) and
  `interleave<G>()` over array sizes across the cache sizes: they need `shop::schedule()` and
  `interleave<G>()`, which are not on master yet (pull requests 73 to 75).
- A loop that hands out one index at a time needs `spread_each` (pull request 72).
