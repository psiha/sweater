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

A fired item must not stay queued behind a busy worker while other workers sleep.
The pool ensures this with four mechanisms:

1. The dispatch skips a worker that is running an item and picks an idle one.
2. A thread that queues an item behind a busy worker wakes an idle worker.
3. A worker that is about to run an item wakes idle workers for the items that are
   still queued, one for each but at most four, if an item was queued on it before
   it became busy or if it was woken by wake 2 or 3 itself. So each worker that is
   woken this way wakes the next ones once it has taken an item, until the queue is
   empty or no worker is idle. If a worker that was picked has started an item of
   its own in the meantime, another one is woken instead. The same holds for
   wake 2.
4. A freshly woken worker passes the wake on along a binary tree over the worker
   indices while more than one item is in the shop.

Wake 3 asks that the queue still holds an item, because the item that was queued on
the worker may be the one that it is about to run. It does not stop after one
worker, because wake 4 does not reach every idle worker: a worker that is busy, or
whose thread has not started yet, is not woken and passes nothing on, so the
workers below it in the tree stay asleep.
`ABurstFiredPastBusyWorkersRunsOnAllTheOthers` holds some workers and fires a burst
for the rest: with a single wake 3 part of that burst waits until another item
ends. Wake 4 asks that more than one item is in the shop, because a woken worker
that wakes more workers for a single item adds wakes, each of which wakes more in
turn. A spread does not depend on this tree, because its invites carry a wake
tree of their own (see `docs/spread.md`).

A call that a worker queues with `submit_raw()`, and so a coroutine that awaits
`schedule()` on a worker, is not a fired item in this sense. It goes to the queue
of that worker without a signal, like a yield, and wakes nobody (see
`docs/coroutines.md`): if a worker queues several and the first one takes long,
the others wait until a worker that is awake looks for work. Such calls do not hold
up fired items. A worker takes whichever item it finds first, so one that was woken
for a fired item can take such a call instead. It then wakes another worker,
because the fired item is still queued (`ItemsFiredPastQueuedRawCallsAllStart`).

A wake is a system call, and it takes some 20 to 60 us until the woken worker
runs. If the worker that has a burst woke a worker for every item of it, it would
make all of these calls before it runs its own item, for workers that then find
nothing: one worker runs a burst of 100 empty items in less time than the first
wake takes. In a pool of 47 workers that was 47 calls for such a burst. With four
wakes per worker it is over after about eight, and a burst of long items still gets
the whole pool in a few steps.

The workers that are woken do not divide the items among themselves: those that look
at the queue at the same time read the same number of items, and each wakes up to
four workers for it. So near its end a burst can wake more workers than it has items
left. The table has the system calls that wake a worker, per burst fired at a
sleeping pool (medians of 5 runs of 20 bursts; Intel Core Ultra 7 255H, WSL2 with 12
threads, clang 23). "Before" is the pool with a wake 3 that wakes one worker and
does not go on. "Two, no tree" wakes two workers per worker and has no wake 4.

| burst       | 11 workers: before | the pool | two, no tree | 47 workers: before | the pool | two, no tree |
|-------------|-------------------:|---------:|-------------:|-------------------:|---------:|-------------:|
| 3 x 0 us    |                5.3 |      5.5 |          3.0 |                5.3 |      5.4 |          3.0 |
| 10 x 0 us   |                7.0 |      7.5 |          3.1 |                9.1 |      7.7 |          3.0 |
| 30 x 0 us   |                7.6 |      7.7 |          3.2 |                9.1 |      7.7 |          3.1 |
| 100 x 0 us  |                8.5 |      8.6 |          3.2 |               10.6 |      8.4 |          3.2 |
| 100 x 1 us  |               10.8 |     10.6 |          9.1 |               21.8 |     20.3 |          6.4 |
| 10 x 20 us  |               10.3 |     10.9 |          9.1 |               15.9 |     16.1 |          6.9 |
| 30 x 20 us  |               10.8 |     11.0 |         11.0 |               24.7 |     39.6 |         13.8 |
| 100 x 20 us |               10.9 |     11.0 |         11.0 |               36.0 |     48.0 |         20.1 |

The pool of 47 workers has about four times as many as the machine has threads.
There the pool makes more wake calls for bursts of long items than before, because
before part of its workers stayed asleep. Two wakes without the tree need the
fewest calls, but a large pool then fills more slowly. The times of these variants
have not been compared on a machine with as many threads as workers.

Wake 3 counts all entries of the queue, and so also the tickets and invites of
spreads. On the pool of 11 workers the wake calls and signals per spread differ from
those before by no more than they do from run to run. On the pool of 47 workers,
spreads made one right after the other cause 10 to 60% more wake calls and 20 to 60% more signals
than before, and nested ones 20 to 50% fewer wake calls.

The other measurements in this document were taken with a wake 3 that wakes one
worker only, and with the spread design that queued a spread's pieces on the
workers and woke only the root of this tree, so their spread rows describe that
design.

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
  has not woken yet, because its idle bit is still set. The tree then brings the
  first two workers before that worker has taken an item. Wake 3 brings the others
  with or without the tree, so no item waits without it. The table above has a
  variant without the tree.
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
