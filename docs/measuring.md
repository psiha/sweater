# Measuring and testing

## Running the tests

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure --timeout 300
```

The comment at the top of each file in `test/` says what it checks. Run a change to the pool in Debug and
Release. Debug builds have the assertions; Release builds have the timing that shows races. CI
(`.github/workflows/gh-actions.yml`) builds the implementations and options one by one, and shows the flags
for each.

**On a busy machine** `ABurstOfEmptyItemsDoesNotWakeTheWholePool` says nothing: it counts the workers that a
burst wakes, and more are woken while they have to wait for a CPU. On Linux the test is skipped then, on other
systems it can fail.

**ThreadSanitizer.** Run with `TSAN_OPTIONS=suppressions=<repository>/test/tsan.supp`. The suppressed
reports are inside the moodycamel queue: it orders its data with separate fences, which ThreadSanitizer does
not know. A report about the pool itself is a defect.


## Method

A thread pool is easy to measure wrongly. `sweater_shop_bench` (fired items), `sweater_spread_bench`
(spreads), `sweater_platform_bench` (own pool against the system's) and `sweater_interleave_bench` are built
on request; the comments at the top of their files describe the options. For the cases that pools are
usually compared on see [the benchmark suite](benchmarks.md).

- Compare builds with the same compiler and flags, in Release, on one machine. Never mix two machines in one
  comparison.
- Look at the load of the machine before every run. Nothing else may run, no build and no second benchmark.
- Run at least 10 rounds. Alternate the builds, change their order from round to round, and shuffle the
  order of the rows with a seed that all builds of a round share.
- Report medians and ranges. Count a difference only where the ranges do not overlap: with many rows some
  differences appear by chance.
- Measure under default scheduling, beside threads that spin, and on Linux also under `SCHED_FIFO`. A
  `SCHED_FIFO` thread is not taken off its core by ordinary threads, which hides the cost of that. Verify
  that the setting took effect: it can fail without a message.
- Measure on AMD and Intel servers, on Apple silicon and on Windows. A wake and a spin hint cost very
  different amounts there, which can change the better choice.
- Write down the machine, the compiler, the load and the number of rounds with every figure.


## Traps

- **Empty loops reward running alone.** A spread without work is fastest when no worker joins it. Use
  iterations with real work, and count the threads that took part.
- **A shared counter can cost more than the work.** Count in one counter for each thread.
- **The cost of a fired item is the number of wakes.** An extra wake is cheap or expensive depending on
  whether the woken worker takes the core of the thread that woke it. The same change can help under one
  kind of scheduling and harm under another.
- **The slowest percent varies a lot.** Overlapping ranges there are not a regression.
- **`nice 10` on macOS** keeps a process off the fast cores. Do not measure with a lowered priority.
- **Cores that never run your threads.** Windows keeps the low-power cores of some processors parked. State
  the number of usable CPUs, not the number in the data sheet.
