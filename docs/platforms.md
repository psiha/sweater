# The generic pool on macOS and Windows

Windows and Apple builds use the platform's own pool by default (the Windows
thread pool and GCD). This document records how the generic pool compares with
them and why its spin and queue settings differ between platforms. The numbers
come from `sweater_platform_bench`, whose header comment describes its scenarios
and options.

## The generic pool against the platform pools

Medians of 10 interleaved rounds, with a rotated order of the arms, Release.
**Bold** marks a platform pool value whose range over the rounds does not overlap
the range of the generic pool.

### Windows, Intel Core Ultra 7 255H (16 threads), clang-cl

Other processes ran on the machine during the measurement.

| scenario                                         | generic | Windows thread pool |
|--------------------------------------------------|---------|---------------------|
| fire an empty item, ns per item                  |     346 |             **535** |
| item fired into an awake pool, time to start, ns |     400 |            **5750** |
| empty spread of 16, us                           |    2.15 |            **12.1** |
| empty spread of 1024, median, us                 |    24.9 |            **32.7** |
| empty spread of 1024, p99, us                    |      69 |                  82 |
| spread of 16 x 20 us                             |    47.6 |             **138** |
| spread of 1024 x 1 us                            |      99 |             **228** |
| nested spreads, depth 3, us                      |     411 |            **3093** |
| 12 outside threads spreading, median, us         |     170 |                 156 |
| 12 outside threads spreading, p99, ms            |     3.9 |                 3.3 |
| process CPU per spread, one every 2 ms, us       |     385 |             **103** |
| pool CPU per item, one every 1 ms, us            |     202 |             **8.8** |
| submit while all workers are held, ns per item   |      44 |             **191** |

The generic pool is faster at most rows. The thread pool uses far less CPU when
work only trickles in, because the generic workers spin before they sleep. With
many outside threads spreading, the thread pool adds threads while the generic
pool queues the spreads behind its fixed set, and its slowest percent was lower
than the generic pool's in some runs and level in others.

### macOS, Apple M4 Pro (8 performance and 4 efficiency cores)

| scenario                                         | generic |     GCD |
|--------------------------------------------------|---------|---------|
| fire an empty item, ns per item                  |     384 | **122** |
| item fired into an awake pool, time to start, us |     9.2 |     3.1 |
| empty spread of 12, us                           |    0.71 |**0.44** |
| empty spread of 1024, us                         |    14.9 |**0.54** |
| spread of 12 x 20 us, median, us                 |      68 |      73 |
| spread of 12 x 20 us, p99, us                    |      89 | **262** |
| spread of 1024 x 1 us, median, us                |     173 |     176 |
| spread of 1024 x 1 us, p99, us                   |     234 | **701** |
| nested spreads, depth 3, us                      |     440 |     510 |
| 12 outside threads spreading, median, us         |     215 | **331** |
| 12 outside threads spreading, p99, ms            |     2.9 | **1.1** |
| spread every 2 ms, median, us                    |    28.9 |**46.6** |
| pool CPU per item, one every 1 ms, us            |      37 |   **9** |
| submit while all workers are held, ns per item   |      32 | **100** |

GCD is about three times faster for a stream of tiny fired items. A sample of
that row on the generic pool shows many workers awake at once: about 7.8 cores are
busy against about 2.6 for GCD. The workers spend much of their time in the
loop that yields and looks again when the queue is not empty but a steal finds
nothing, and in the semaphore's spin. The submitting thread spends most of its
time on the item and in-flight counters, the queue and the wake. The same row
runs at 120 ns per item when a lowered priority leaves the process about 3 cores,
and at 250 ns with no spin, so the cost comes from the number of awake workers.
Putting the item counter on a cache line of its own does not change the row. When
every worker is blocked, GCD adds threads, and the generic pool lets the caller
run its spread alone.

## Spinning before sleep

A worker spins for `worker_spin_count` rounds of eight spin hints before it
sleeps. The same count lasts very different times on different cores.

- On x86 a `pause` takes 9 to 16 ns on the performance cores and 18 to 39 ns on
  the efficiency cores of an Arrow Lake CPU, so 1000 rounds spin for 70 to 310
  us. The x86 default is 300 rounds.
- On the Windows machine above, 300 rounds use 96 against 254 ms of CPU for 250
  spreads at one every 2 ms (disjoint ranges) and 202 against 481 us per item at
  one every 1 ms (overlapping ranges). The cost is the median empty spread of
  1024 iterations, 24.9 against 18.7 us, while its p99 improves from 133 to 69 us
  (both with disjoint ranges). The other latency rows overlap.
- A sweep of the count on the same machine, with a different spread
  implementation, shows that 100 rounds reduce the idle CPU further, but an item
  fired 20 us after the previous one then starts after 7.7 us instead of 0.4 us.
  With no spin the generic pool comes close to the thread pool's CPU use, at 9.9
  us fire latency and much slower spreads. On a loaded Linux Zen 4 machine, also
  with a different spread implementation, 300 rounds use about 40% of the CPU of
  1000 rounds while mostly idle, with overlapping ranges.
- On the Apple M4 Pro the default stays at 1000 rounds. No spin makes a fired
  item of a stream 33% cheaper and empty spreads 41% cheaper, but the second
  thread of a spread arrives 1.4 us later. 10 000 rounds make small spreads 19 to 28%
  faster, but use four times the CPU under a trickle of work, 4.8 ms per second
  of idle time, and make fired items 32% slower.
- A spin bounded by time instead of by rounds would remove the spread between the
  core types. It would change the meaning of the public `worker_spin_count`.
- On x86 an idle worker yields its core every 32 rounds of its spin
  (`spin_rounds_per_yield` in semaphore.hpp); the caller of a spread, which spins
  for its helpers, does not. Without it, on a 32 thread AMD Zen 5 machine beside 16 busy
  threads, threads of the pool that were woken or held a piece waited for a core
  until a spinning worker went to sleep, one whole spin window (docs/spread.md,
  "Waking a sleeping pool"). On Arm a spin of 1000 rounds lasts about 3 us, about
  as long as a few yields, and does not yield.

## The spin hint on Arm

The spin hint on AArch64 is `yield`. On Neoverse V2, Neoverse N1 and Apple M4
cores a `yield` costs about as much as a `nop` (0.33 to 0.39 ns), and an `isb`
costs 9 to 11 ns.

- Replacing `yield` with `isb` without changing the round counts makes every spin
  20 to 27 times longer. That speeds up small spreads by 20 to 33% and an item
  fired shortly after another by up to 90%, and multiplies the idle CPU time by
  50 to 90. A `yield` with a 20 times longer budget gives the same results on
  Neoverse N1.
- At the same spin duration `isb` brings no clear gain. On Neoverse V2 an empty
  spread of 1024 iterations gets about 20% slower and the idle CPU time 83% higher,
  while a signal of a contended semaphore gets 17 to 30% cheaper and a fired item
  8% cheaper. On N1 a spread of 1 us iterations gets about 4% slower. The runs on
  the M4 contradict each other.
- `wfe` with an armed exclusive monitor wakes no sooner than a plain spin and is
  charged the same CPU time. An idle `wfe` returns only at the next event of the
  event stream (1.3 us on macOS, 23 to 67 us inside Linux guests), so it oversleeps
  short budgets, and it made a contended semaphore signal 75% slower on the M4 and
  145% slower on Neoverse N1. `wfet` is not in the baseline of Apple M1 or the
  Neoverse cores, and on the M4 the event stream ends it before its deadline.
- A wake through the operating system takes 2.9 to 5.4 us against 0.04 to 0.2 us
  for a spinning waiter, which is why the length of the spin matters more than
  the hint.
- A test-and-test-and-set spin lock is 13% faster with eight threads on Neoverse
  V2 but 74 to 96% slower with four threads on the M4, so the spin lock tests and
  sets in one step. Its only user in the pool has at most two threads contending.

## Other platform decisions

- **No per-worker queue limit on desktop systems.** A limit of 4096 queued items
  per worker makes `fire_and_forget()` fail while all workers are busy, and a
  caller that retries while it holds the workers never returns. Removing the
  limit makes nothing measurably slower. Android and Apple's embedded systems
  keep the limit to bound the memory of the queue.
- **Pool size on a hybrid CPU.** Sizing the pool to 14 or 12 threads instead of
  all 16 changes no timing measurably, so the pool follows the affinity mask. The
  pieces of a spread are claimed one at a time, so a thread on a core that is
  rarely scheduled claims few of them.
- **Thread quality of service.** Creating and driving the pool from a user
  initiated thread on macOS changes nothing for the generic pool, whose workers
  keep the default class. Forcing Windows power throttling off changes no row.
  Forcing it on makes only the p99 of the paced spreads and the drain of a
  saturated pool worse.

## Measuring again

Build `sweater_platform_bench` in Release for each revision, run one
implementation per process (`--impl=generic` or `--impl=native`), alternate the
arms round by round for at least 10 rounds, and count a difference only where the
ranges over the rounds do not overlap. Record the load of the machine before
every run, and do not measure under a lowered priority: under `nice 10` macOS
keeps a process off the performance cores, and small spreads then use about three
threads.
