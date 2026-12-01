# The fire path of the generic pool

`fire_and_forget()` queues one item on one worker and signals that worker. The
wakes that the pool performs around this signal decide most of the cost of a
fired item. This document records why the pool wakes workers the way it does and
what the alternatives measured.

## The cost is wake traffic

On an idle 32 thread machine a stream of empty fired items costs the submitting
thread roughly 500 to 900 ns per item, while a submit onto a pool whose workers
are all busy costs about 40 to 60 ns. Submit and completion times are equal in
these runs. Signalling a parked worker is a system call, and every worker that
wakes without finding an item adds traffic on the words that the other threads
use. The cost of the fire row therefore follows the number of wakes per item and
not the number of instructions on the submit path.

## The wakes

An item must not stay queued behind a busy worker while other workers sleep. The
pool ensures this with four mechanisms:

1. The dispatch skips a worker that is running an item and picks an idle one.
2. A thread that queues an item behind a busy worker wakes an idle worker.
3. A worker that takes a token while another item waits behind it wakes an idle
   worker.
4. A freshly woken worker passes the wake on along a binary tree over the worker
   indices while more than one item is in the shop.

Wake 3 asks that the queue still holds an item, because the token may belong to
the item that the worker is about to run. Wake 4 asks that more than one item is
in the shop, because a woken worker that wakes more workers for a single item
adds wakes, each of which wakes more in turn. A spread does not depend on this
tree, because its invites carry a wake tree of their own (see `docs/spread.md`).

The measurements in this document were taken with the spread design that queued
a spread's pieces on the workers and woke only the root of this tree, so their
spread rows describe that design.

The tables show the effect of removing or narrowing each part on a stream of
200 000 empty items on an Intel Xeon Platinum 8581C with 31 workers, under
`SCHED_FIFO` 50. "Tree wakes" counts the calls that pass a wake on along the
tree, and "empty" counts the returns of a worker from its wait that were not
followed by an item. Each row is a build of the pool with the named parts, and
every figure is the median of 10 rounds.

| variant                                                 | ns per item | tree wakes per item | empty per item |
|---------------------------------------------------------|-------------|---------------------|----------------|
| earlier pool: no wakes 1 to 3, unconditional wake 4     |         666 |                1.83 |           1.84 |
| wakes 1 to 3 added, wakes 3 and 4 unconditional         |         932 |                2.32 |           2.19 |
| the same without wake 1                                 |         950 |                1.95 |           2.08 |
| the same without wake 2                                 |         894 |                2.27 |           2.07 |
| the same without wake 3                                 |         760 |                1.33 |           1.30 |
| the same without wake 4                                 |         649 |                0.00 |           0.28 |
| the same without wakes 1, 2 and 3                       |         678 |                1.01 |           0.96 |
| wake 3 only while the queue holds an item               |         841 |                1.94 |           1.82 |
| busy mark in the token word instead of the busy flag    |         906 |                2.12 |           1.97 |

A second run measured the two conditions on wake 4. In that run the pool with
unconditional wakes took 937 ns and the pool without wake 4 took 659 ns.

| variant                                                 | ns per item | tree wakes per item | empty per item |
|---------------------------------------------------------|-------------|---------------------|----------------|
| wake 4 only while more than one item is queued          |         644 |                0.09 |           0.30 |
| wake 4 only while more than one item is in the shop     |         727 |                0.44 |           0.70 |
| wake 3 conditional, wake 4 with the queued count        |         629 |                0.17 |           0.30 |

The futex system calls stay at about 0.02 per item in every variant, so the cost
comes from the extra wakes and not from the system calls. On a saturated pool the
busy check of the enqueuing thread costs 47.6 against 40.2 ns per item on an AMD
EPYC 9B45.

## Choices that were measured and not taken

- **No wake tree.** It is the fastest variant for a stream of fired items, but a
  burst fired at a sleeping pool can land on one worker that was signalled and
  has not woken yet, because its idle bit is still set. Only wake 3 then brings
  other workers, one for each item that this worker starts, so a long first item
  holds the rest back. `ABurstFiredAtASleepingPoolRunsOnSeveralWorkers`
  fails without the tree. Replacing the tree needs another mechanism for such
  bursts.
- **Wake 4 while more than one item is queued.** It makes a stream of fired items
  cheaper still, but it reads the depth of the queue on every wake, which slows
  spreads down. The next section has the numbers.
- **A busy mark in the token word of the worker's semaphore** makes the busy flag
  and the token count one atomic object, so that their handshake needs no fence.
  The scheme is sound (the token word is not the futex word, and only the owner of
  a worker's semaphore waits on it), but it does not recover the cost of the
  wakes.

## The cost of reading the queue depth

The depth of the queue is a sum over its sub-queues, so reading it loads the head
and the tail of every sub-queue, which are words that other threads write. With
the queued count as its condition, every woken worker pays this before it wakes
the next workers of the tree. A separate build tells the read apart from the
decision: it reads the depth after every wake, ignores the result and keeps the
unconditional wake 4. The tables compare the unconditional wakes, the pool, the
queued count and this build. Times are medians over 12 rounds under default
scheduling on 32 threads (16 cores) of an AMD EPYC 9B45 and of an Intel Xeon
Platinum 8581C, with Linux, clang 21 and ThinLTO. All times except the fire
submit are in microseconds.

AMD EPYC 9B45:

| row                                  | unconditional | pool | queued count | read only |
|--------------------------------------|--------------:|-----:|-------------:|----------:|
| fire submit, ns per item             |           835 |  679 |          596 |       795 |
| 32 x 20 us, parked pool              |           103 |  103 |          109 |       109 |
| 200 us of work, parked pool          |          73.1 | 75.1 |         80.6 |      80.0 |
| 1 ms of work, parked pool            |           117 |  118 |          132 |       131 |
| 32 x 20 us, spinning pool            |          43.7 | 43.4 |         29.7 |      30.6 |
| empty spread of 32                   |          12.5 | 11.9 |         10.7 |      12.5 |
| back-to-back spread of 1024          |          48.2 | 48.4 |         48.4 |      48.5 |

Intel Xeon Platinum 8581C:

| row                                  | unconditional | pool | queued count | read only |
|--------------------------------------|--------------:|-----:|-------------:|----------:|
| fire submit, ns per item             |           754 |  640 |          624 |       722 |
| 32 x 20 us, parked pool              |          52.3 | 52.5 |         58.8 |      59.1 |
| 200 us of work, parked pool          |          36.6 | 36.4 |         44.3 |      44.0 |
| 1 ms of work, parked pool            |          64.5 | 64.2 |         74.8 |      74.5 |
| 32 x 20 us, spinning pool            |          45.1 | 44.5 |         30.7 |      31.8 |
| empty spread of 32                   |          12.6 | 12.4 |         11.5 |      13.0 |
| back-to-back spread of 1024          |          55.5 | 54.8 |         55.2 |      53.9 |

The same machines with the process restricted to 12 threads (6 cores with both
threads), 10 rounds:

| row                                    | unconditional | pool | queued count | read only |
|----------------------------------------|--------------:|-----:|-------------:|----------:|
| AMD: fire submit, ns per item          |           296 |  265 |          252 |       291 |
| AMD: back-to-back spread of 1024       |          10.2 | 10.1 |         10.7 |      10.8 |
| Intel: fire submit, ns per item        |           698 |  627 |          625 |       698 |
| Intel: back-to-back spread of 1024     |          17.8 | 17.2 |         20.3 |      20.1 |
| Intel: empty spread of 1024, p50       |          17.5 | 17.1 |         19.9 |      20.8 |

- The read alone reproduces the cost of the queued count. On 32 threads, spreads
  of work on a parked pool take 3 to 21% longer with the queued count, and the
  read that decides nothing costs the same. On 12 Intel threads back-to-back
  spreads take 13 to 14% longer with either, and on 12 AMD threads 5 to 6%.
- On 12 threads a separate probe of back-to-back spreads shows every build waking
  the same 11 workers per spread and sleeping next to never, so the cost is time
  inside the woken workers. On the Intel machine a spread of that probe takes
  17.5 us without the read, 18.9 us with the queued count and 19.9 us with the
  read alone.
- On 32 Intel threads the probe takes 1030 L2 load misses per back-to-back spread
  with the unconditional wakes, 1282 with the added read, 1409 with the queued
  count and 944 with the pool.
- The read alone also reproduces the faster spreads on a spinning pool, so the
  delay changes which threads claim the pieces. The gain does not come from the
  decision that the queued count takes.

## Measured results

Median fire submit in `sweater_shop_bench`, ns per item:

| machine                                             | unconditional | pool |
|-----------------------------------------------------|--------------:|-----:|
| AMD EPYC 9B45, Linux, default scheduling            |           835 |  679 |
| AMD EPYC 9B45, Linux, `SCHED_FIFO` 50               |           766 |  688 |
| AMD EPYC 9B45, Linux, 16 spinning threads beside    |           697 |  626 |
| Intel Xeon 8581C, Linux, default scheduling         |           754 |  640 |
| Intel Xeon 8581C, Linux, `SCHED_FIFO` 50            |           744 |  628 |
| Intel Xeon 8581C, Linux, 16 spinning threads beside |           674 |  627 |
| Intel Core Ultra 7 255H, Windows, clang-cl          |           365 |  328 |
| Intel Core Ultra 7 255H, WSL2, clang, ThinLTO       |           355 |  329 |
| Apple M4 Pro, macOS, generic pool                   |           246 |  220 |

- On the Linux servers the back-to-back spreads, the empty spreads of 1024
  iterations and the work rows on a parked pool stay within a few percent of the
  unconditional wakes in most cases under all three schedules. On the AMD machine
  an empty spread of 32 takes 20% longer beside the spinning threads.
- A serial stream of fired items makes the workers return from their wait 0.89
  times per item on the AMD machine instead of 2.36, and a small spread 22 times
  instead of 27.
- Fired items submitted beside 4 spreading threads take 15 to 30% longer per item
  on the AMD machine (under `SCHED_FIFO` in all 12 rounds), and between 9% less
  and 11% more on the Intel machine.
- On the Apple M4 Pro, with a CI job running beside every run, a fired item on an
  idle pool starts after 0.94 instead of 4.2 us at the median under default
  scheduling and after 1.7 instead of 7.5 us beside 6 spinning threads. Under
  default scheduling the empty spread of 1024 iterations took 17.5 instead of
  9.5 us at the median, with overlapping ranges, and beside the spinning threads
  that row is level.

## Measuring again

Build `sweater_shop_bench` (not a ctest) in Release, with link-time optimisation
on both the library and the benchmark, and run the arms alternately on one quiet
machine for at least 10 rounds, rotating the order of the arms. Compare medians
and count a difference only where the ranges over the rounds do not overlap. Run
once under `SCHED_FIFO`, once under default scheduling and once beside spinning
threads, because a `SCHED_FIFO` thread is never preempted and therefore hides the
latencies that preemption causes. A change to a wake condition also needs the
spread rows, on a parked pool and on a pool smaller than the machine. Per-item
counts of the wakes need counters added to the wake paths and to the
`worker_sleep_*` events.
