# Measuring the pool

A thread pool is easy to measure wrongly. This document records the method that
the design decisions of sweater rest on and the traps that it avoids. The shop
benchmark (`sweater_shop_bench`, `test/shop_overhead_bench.cpp`) and the spread
benchmark (`sweater_spread_bench`, `test/spread_bench.cpp`) are not ctests and
are built on request.

## Method

- Build every revision under comparison with the same compiler and flags, in
  Release. Run the revisions one binary at a time on one machine, and never mix
  the results of two machines or processor families in one comparison.
- Run at least 10 rounds. Interleave the revisions, rotate their order from round
  to round, and shuffle the order of the rows with a seed that all revisions of a
  round share.
- Report medians together with their ranges, and count a difference only where the
  ranges over the rounds do not overlap. With 10 rounds and many rows, other
  differences appear by chance.
- Run both under `SCHED_FIFO` and under default scheduling beside spinning threads.
  A `SCHED_FIFO` thread is never preempted, so that regime hides the latency of a
  caller that waits for a thread taken off its core. Verify the scheduling class of
  the measured process, because setting it can fail silently.
- Measure on both AMD and Intel server processors, on Apple silicon and on Windows.
  Wake costs and spin durations differ enough between them to change which
  alternative wins.
- Record the load of the machine before every run. A loaded machine gives
  indicative figures only.

## Traps

- **Empty bodies reward running on the caller alone.** A spread with no work is
  fastest when no worker joins it. Rows that judge a spread need work in their
  iterations, calibrated at start-up, and the number of threads that took part.
- **A shared counter can cost more than the work.** With nested spreads of 35 ns
  leaves, an atomic add of every leaf to one counter took 72% of all samples.
  Count in a counter per thread.
- **Wake driven rows depend on the scheduling regime.** The cost of a fired item is
  mostly the number of wakes that it causes, and an extra wake can be cheap or
  expensive depending on whether the woken worker preempts the submitter. The same
  change can then change sign between a loaded run without `SCHED_FIFO` and a run
  with it.
- **Overlapping ranges are not a tail regression.** The 99th percentile and the
  maximum vary a lot between rounds.

## Link-time optimisation

The small functions of the fire path (the producer token lock, the semaphore
signal and the work accounting) are defined in `.cpp` files and marked
`PSI_SWEATER_LTO_INLINE`. They are inlined into a consumer's translation units only
with link-time optimisation on both the library and the consumer's target
(`INTERPROCEDURAL_OPTIMIZATION`); see `sweater.cmake`.

The marks make the inlining certain, but they do not change the time of the fire
rows. With link-time optimisation Clang and GCC inline these calls without them,
and without it a caller in another translation unit cannot inline them with them.
Defining the functions in headers instead also measures level. Fire submit,
median ns per item:

| build                                  | without the marks | marked definitions | definitions in headers |
|----------------------------------------|-------------------|--------------------|------------------------|
| AMD Zen 4, Clang, LTO                  |               540 |                545 |                    548 |
| AMD Zen 4, Clang, no LTO               |               591 |                592 |                    589 |
| AMD Zen 4, GCC, LTO                    |               588 |                593 |                    577 |
| AMD Zen 4, GCC, no LTO                 |               568 |                570 |                    572 |
| Apple M4 Pro, Apple Clang, LTO         |               589 |                587 |                    585 |

All ranges of a row overlap. The Zen 4 machine was heavily loaded during the runs.
The fire rows are bounded by the wakes of the workers, not by the calls on the
submit path.
