# The generic pool on macOS and Windows

Windows and Apple builds use the platform's own pool by default (the Windows
thread pool and GCD). This document records how the generic pool compares with
them and why its spin and queue settings differ between platforms. The numbers
come from `sweater_platform_bench`, whose header comment describes its scenarios
and options.

## The generic pool against the platform pools

Medians of 10 interleaved rounds, with a rotated order of the arms, Release,
taken on a machine that was idle apart from the benchmark.
**Bold** marks a platform pool value whose range over the rounds does not overlap
the range of the generic pool.

### Windows, Intel Core Ultra 7 255H, clang-cl

The machine has 16 logical processors: 6 performance cores, 8 efficiency cores
and 2 low-power efficiency cores. Windows keeps the 2 low-power cores (CPUs 14
and 15) parked, so they never run the pool's threads. The usable machine is 14
cores, and the generic pool ran with 14 workers (`--threads=14`). The Windows
thread pool chose its own thread count. The machine was otherwise idle: the
other sessions on it were paused for the whole measurement.

| scenario                                         | generic | Windows thread pool |
|--------------------------------------------------|---------|---------------------|
| fire an empty item, ns per item                  |     292 |             **552** |
| item fired into an awake pool, time to start, ns |     350 |            **5350** |
| empty spread of 14, us                           |    1.55 |            **12.7** |
| empty spread of 1024, median, us                 |     5.8 |            **32.4** |
| empty spread of 1024, p99, us                    |    12.4 |            **88.5** |
| spread of 14 x 20 us, median, us                 |    44.6 |             **116** |
| spread of 1024 x 1 us, median, us                |    95.8 |             **208** |
| nested spreads, depth 3, median, us              |     262 |            **3255** |
| 12 outside threads spreading, median, us         |     130 |                 265 |
| 12 outside threads spreading, p99, ms            |    4.0  |                 3.6 |
| process CPU per spread, one every 2 ms, us       |    1045 |              **95** |
| pool CPU per item, one every 1 ms, us            |      71 |            **11.2** |
| submit while all workers are held, ns per item   |      43 |             **218** |

The generic pool is faster at most rows. The thread pool uses far less CPU when
work only trickles in, because the generic workers spin before they sleep. With
many outside threads spreading, the thread pool adds threads while the generic
pool queues the spreads behind its fixed set. The p99 of that row overlaps
between the two pools, and the median of the generic pool is half as long.

### macOS

The table of this comparison was taken on an Apple M4 Pro that also ran CI
jobs, so its figures were noisy and have been removed.

TODO: measure the generic pool against GCD again on a quiet Mac, with the same
rows as the Windows table (fire an empty item, time to start of a fired item,
empty spreads, spreads with work, nested spreads, 12 outside threads, CPU per
spread and per item when work trickles in, submit while all workers are held),
10 interleaved rounds. Two machines are of interest: a Mac with 8 performance
and 4 efficiency cores, and an Apple M1 (4 performance and 4 efficiency cores,
the MacBook Air has no fan and can throttle, so check the clock during the
run). Findings that came from the noisy runs and still hold in outline: GCD is
faster for a stream of tiny fired items, because the generic workers stay awake
and look again while the queue is not empty but a steal finds nothing, and the
generic pool lets the caller run its spread alone when every worker is blocked
while GCD adds threads.

On every Apple CPU the pool takes the active core count (`hw.activecpu`) and runs
on the performance and the efficiency cores alike. The pieces of a spread are
claimed one at a time, so the slower efficiency cores claim fewer of them and
need no special handling. Whether the M1, with its shorter and different
spin hint timings, wants other spin counts than the 1000 rounds used on Arm is
not measured.

## Spinning before sleep

A worker spins for `worker_spin_count` rounds of eight spin hints before it
sleeps. The same count lasts very different times on different cores.

- On x86 a `pause` takes 9 to 16 ns on the performance cores and 18 to 39 ns on
  the efficiency cores of an Arrow Lake CPU, so 1000 rounds spin for 70 to 310
  us. The x86 default is 300 rounds.
- On the Windows machine above (14 usable cores, idle, 8 interleaved rounds),
  300 rounds against 1000 use 0.53 against 1.43 s of CPU for 500 spreads at one
  every 2 ms, and 75 against 162 us of pool CPU per item at one every 1 ms. The
  p99 of the paced spreads is 203 against 289 us. The other rows overlap between
  the two counts: the empty spread of 1024 iterations (5.85 against 5.90 us
  median), the fire latency and the nested spreads.
- Counts below 300 and no spin at all were measured only on earlier revisions
  and on machines that were not idle, so this document gives no numbers for them.
  TODO: measure 0, 100 and 300 rounds again on an idle Windows machine. The cost
  to expect is a slower start of an item fired shortly after another, in return
  for less idle CPU.
- On Apple silicon the default stays at 1000 rounds. TODO: the comparison of 0,
  1000 and 10 000 rounds was taken on a noisy machine and was removed. Measure
  it again on a quiet Mac. The trade to look at is that no spin makes fired items
  and empty spreads cheaper, while the second thread of a spread arrives later,
  and a very long spin makes small spreads faster at several times the idle CPU
  time.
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

TODO: the Apple M4 figures in this section were taken on a Mac that also ran CI
jobs, and the Neoverse figures inside shared cloud guests. They show the size of
the effects, not exact values. Measure them again on a quiet Mac and a quiet
bare-metal Arm machine before relying on a percentage.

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
- **Pool size on a hybrid CPU.** The pool follows the affinity mask and leaves
  out the CPUs that the operating system will never run its threads on (see
  `hardware_concurrency.hpp`): on the Windows machine above the 2 parked
  low-power cores, so the pool has 14 workers and not 16. The pieces of a spread
  are claimed one at a time, so a thread on a core that is rarely scheduled
  claims few of them.
  TODO: measure a pool of 16 against one of 14 on that machine on an idle
  system. Until then the reason for the smaller pool is that two of its
  workers could never run, not a measured gain.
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
