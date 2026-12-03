# Spreads in the generic pool

`spread_the_sweat()` runs a range of iterations on the calling thread and the
workers of the pool, and returns when every iteration has run. This document
records why the mechanism is built the way it is, what it was measured against
and what the alternatives showed. The comments in `impls/generic.cpp` describe
the protocol itself.

## Claimed pieces

A spread does not hand its iterations out up front. Its participants claim pieces
of the range, and the caller takes part. This balances the
load between unequal cores, background load and slow wakes, lets spreads run
concurrently and nested, and completes a spread even when no worker turns up. The
caller waits only for the pieces that workers claimed.

A blocking parallel loop of this shape, with the iterations behind an atomic
cursor in an object of the call, the caller taking part, queue entries that hold
only a pointer, and completion counted by claimed work, is established practice.
libdispatch's `dispatch_apply` is the closest example.

## The size and the owners of the pieces

The pieces shrink as the spread drains (the factoring of Hummel, Schonberg and
Flynn, https://doi.org/10.1145/135226.135232): a first round cuts half of the
range into as many pieces as the spread has participants, a second and a third
round half of what is left each, and a last round the remaining eighth into twice
as many. The pieces go from half a participant's share to a sixteenth of it, in
five claims per participant. With pieces of one size, a quarter of a share each,
the last ones were large and the participants ran out of work at different times:
the caller waited 2.5 to 6 times longer for its helpers after its own last piece,
spreads whose cost grows towards their end were 15-25% slower than with the parts
per worker that came before (115-135% when the last sixteenth was heavy), and
passes over 130 MiB on the Intel machine, where the data sits in the last-level
cache and the work is bound by the cores, 33% slower. Factoring brings these to
level, except spreads of 200 us per participant with random expensive iterations on
the Intel machine, which stay 11% slower.

Every piece of a halving round has an owner: piece i of a round belongs to
participant i (the caller is 0, worker k is k + 1). A participant takes its own
piece of a round first, then the pieces of that round that nobody took, starting
after its own, and then goes on to the next round; the last round is claimed from
one cursor. A thread that spreads over the same data again and again so finds seven
eighths of it on the threads that ran it the time before, in their own caches: on
the AArch64 machine, whose 32 private L2 caches hold 64 MiB together, passes over
30-80 MiB that do little per element were up to twice as slow without owners
(the same thread ran a page in consecutive passes 9% of the time, against 80-90%
with the parts per worker), and are level or within 22% with them; on the AMD
machine streaming and gathering passes over 16-64 MiB take 0.5 to 0.8 times as long
as without owners (0.4 to 0.8 times as long as with the parts per worker), and on
the Intel machine a streaming pass over 32 MiB 0.65 times, while larger passes there
do not change. A participant that is late or has no core
loses its pieces to the others, largest first, as without owners. Only a round cut
into a piece for every participant has owners, and so do the rounds before it: in
a spread of fewer than eight iterations per participant the later rounds have
fewer pieces, whose owners would be the low-numbered participants, the caller
first, which then ran a piece in every round (a 50 us spread of one iteration per
participant took 25 to 50% longer). A spread of more than 64 participants has no
owners.

The price is in spreads that do little work, which pay for the claims. An empty
spread of 1024 iterations takes 6.0 / 12.0 us with the shrinking pieces alone and
8.4 / 15.4 us with the owners too, on the AMD / Intel machine, against 4.7 / 8.6 us
with pieces of one size (and 66 / 119 us with the parts per worker). Spreads of 20
to 100 us on a spinning pool are 5 to 30% (AMD) and 27 to 65% (Intel) slower than
with pieces of one size, all of it from the owners: without them the same spreads
are as fast or up to 17% faster. Owners in the first round only
halve that cost and keep about four fifths of the gain on repeated passes on the
AMD machine (not measured elsewhere). Rejected: sixteen pieces of one size per
participant (small spreads pay for every claim), guided pieces claimed with a
compare-and-swap (empty spreads two to four times slower), two halving rounds
(the heavy tail stays 33-43% slower), the owners' words on cache lines of their own
(empty spreads 9 to 19% faster, spreads of 20 to 100 us 8 to 12% slower on the
AMD machine).

## The state on the caller's stack

The state of a spread lives in a `stack_spread` on the caller's stack, so a spread
allocates nothing and counts no references. A queue entry names a slot that the
shop owns, never a spread, and a worker reaches the state only by joining through
the slot's word with one compare-and-swap. The caller closes the slot, waits until
the helpers that joined have left, and only then returns. An entry that outlives
its spread therefore touches nothing but the slot, which the shop frees after it
has drained its queue. This is the lifetime split of `dispatch_apply`, which reads
the caller's closure only after it has claimed an index, with the reference counted
heap object replaced by a gate that the shop owns.

A worker uses its own slots, one per level of nesting, and every other thread takes
one of a set of shared slots. A spread that finds no free slot runs on its caller
alone and reports `events::spread_without_slot()`.

## How the workers learn of a spread

A spread queues two kinds of entry. One reusable ticket per slot is for workers
that are busy when the spread starts and run out of work while it runs, and each
worker that takes it while seats are left puts it back. Idle workers get an invite
on their own queues: the caller invites one, and every helper that finds seats left
invites up to two more before it joins. At most one ticket per slot and one invite
per worker can be queued, whatever the number of spreads, so nothing limits how
many helpers a spread may ask for. The comments of `spread_slot` describe the
protocol and why neither kind of entry does the job of the other.

A spread invites nobody while an invite to its slot is still queued and the spread
before it in the slot ran alone. That spread was over before its helper could come,
and the worker that runs the invite joins whichever spread is open in the slot by
then and invites the rest. Without the rule a thread that spreads over and over
wakes one more worker for every spread while the worker woken for the spread before
is still on its way, and each invite holds the caller up before it starts on its own
pieces. On an Apple M4 Pro, where the workers fell asleep 1.5 times per spread in a
burst of 8 small spreads, an invite cost its caller 1.2 to 2 us, mostly the system
call that wakes the worker, and the burst took 11.9 us without the rule and 2.5 us
with it. A spread that had helpers says nothing about the invites still queued: the
quick ones have been run, and the ones left may be waiting for a core.

A queue entry cannot be withdrawn. A scheme that queues one entry per invited
helper, each naming its spread, therefore needs a limit shared by all spreads, or
the entries of finished spreads pile up. With such a limit, the stale entries of a
short spread use the limit up, and a long spread that starts right after it gets 4.7
to 5.5 of 32 threads on the machines below.

## Alternatives for the state

- **A heap object per spread with a reference count.** It costs an allocation and
  a free per spread and a reference decrement per participant. An entry that
  outlives its spread keeps the object alive.
- **A registry of active spreads that woken workers scan.** On a loaded 48 thread
  Zen 4 machine it was the fastest on the rows with empty bodies and reached a
  speedup of 6.4 on a 1 MiB loop against 4.5 for the heap object. It is not used
  because the workers have to scan the registry and pin its entries, it changes
  the path of fired items, a wake meant for one spread can serve another and
  strand the helpers of the first, and it needs a policy for fairness between
  spreads. On idle 32 thread machines it also fell short of thresholds set for the
  arrival of helpers, the slowest percent and concurrent callers.

## Alternatives for reaching the workers

The figures of the first four items come from a loaded 48 thread Zen 4 machine
under `SCHED_FIFO` unless they name another machine, on rows that mostly run empty
bodies, where only differences with disjoint ranges count.

- **A limit on the invitations shared by all spreads**, made cheaper by queueing
  them in bulk and bounding the wakes by the unclaimed pieces. Small spreads get
  about 3 times faster, but bursts leave more stale entries (a mean of 26 against
  6.7) and a fired item after them starts later (1.67 against 1.08 us). The limit
  still leaves 57% of the nested spreads that want helpers with none.
- **A budget of helpers per spread, divided by the nesting width**, as libdispatch
  does, with no shared limit. Nested spreads get about 3.5 times faster, but spreads
  from outside the pool are not bounded: the stale entries reach about 32 800, the
  16 bit item counter wraps and fired work waits behind them.
- **One queue entry per thread and nesting level, put back while helpers are
  missing**, as the only way to reach the workers. Small spreads get about 7 times
  faster with no allocation and a few stale entries, but helpers arrive through one
  entry, one after another. The pool keeps the entry as the ticket and adds the
  invites for idle workers.
- **One range of iterations per participant, with stealing.** With 16 to 128 MiB
  of data the same thread processes the same pages in repeated passes (0.998 of
  the time against 0.036), which makes each element 2.6 to 3 times cheaper, but
  spreads of 1024 iterations and large no-op spreads get about 50% slower. It
  would suit an optional layer for loops over large data, not the default.
- **Seats bounded by the unclaimed pieces**, lowered in halving steps as pieces are
  claimed, so that late helpers wake fewer others. On the cloud machines below it
  makes the spread on a fully held pool slower (2.52 to 3.21 us on AMD, 3.56 to
  3.79 us on Intel) and empty spreads of 1024 iterations slower (4.29 to 5.11 us
  and 5.34 to 7.07 us), adds to the entries that the workers run per small spread,
  and makes the 99th percentile of bursts of small spreads 15 to 45% slower. Its
  only gain is 3% on nested spreads of depth 4 on AMD.
- **Bulk enqueue of the invitations.** With a ticket and invites there is nothing
  left to enqueue in bulk.
- **No wake tree for fired items.** The invites form a tree of their own, but a
  burst of fired items still needs the tree of `propagate_spread_wake()`. Without
  it, the test `FiredProbesRunWhileWorkersWaitForNestedSpreads` fails every time.
- **A wider invite fan-out at the start of a spread** has not been measured.
- **No invite while any invite to the slot is still queued**, whether or not the
  spread before ran alone. Under background load on the AMD machine below, the
  invites still queued when a spread starts are mostly those of workers that wait
  for a core, and repeated passes over 16 MiB get a speedup of 7.4 instead of 12.5.

## Waking before joining

A helper that has joined a spread holds the caller until it leaves. A helper that
wakes other workers while joined can lose its core to one of them: the kernel may
place a woken worker on the waker's core and run it first, and that worker spins
for work before it sleeps. On the Intel machine under background load this held
the caller for about 120 us and made the 99th percentile of a 50 us spread from a
parked pool 144 us. Every helper therefore wakes the others before it joins, which
brings the percentile to 32 us. A helper that steps out of the spread while it
wakes the others removes the tail too, but some spreads then lose a helper (the
99th percentile of a 1 ms spread on a spinning pool goes from 47 to 64 us).

## Prior art

| system                        | how helpers learn of a loop                                           | late helpers                                            |
|-------------------------------|-----------------------------------------------------------------------|---------------------------------------------------------|
| libdispatch `dispatch_apply`  |                              one batch of pointer sized continuations | drop their reference; the caller waits for claimed work |
| Chromium `PostJob`            | the job is queued at most once and queued again below its concurrency |               are refused; `Join` runs only its own job |
| OpenXLA `Worker::Parallelize` |                  binary fan-out of tasks while the queue is not empty |                                        count zero items |
| OpenCV `parallel_for_`        |             the job in each worker's own slot, without a shared queue |  bounded by the thread count; nested loops run serially |
| HPX `index_queue_spawning`    |                               one task per worker holding a reference |                    return without touching the function |
| Halide runtime                |                          a global list of jobs that idle workers scan |                                         cannot be stale |
| oneTBB                        |                        at most two sleepers woken per step of a chain |                                   no invitation entries |
| LLVM `parallelFor`            |                  closures on a shared stack that the caller also runs |                                  every closure must run |

Systems that bound stale work bound it per call, keep a single reusable entry per
job, or cap wakes. None of those listed shares a limit on queued entries between
loops.

## Tests

The tests overwrite the caller's stack with a trap pattern after each spread
returns, nest spreads deeper than a worker has slots, and run more outside threads
at once than there are shared slots. An owner that does not wait for its helpers,
a helper that joins without a seat and seats that are never zeroed each crash
`NoWorkerTouchesTheStateOfASpreadThatReturned`. ThreadSanitizer reports no race on
the gate word, a slot or the state of a spread; its reports are in the element
storage of the moodycamel queue, which orders its publication with standalone
fences that ThreadSanitizer does not model. The memory orders have not been
checked with a weak-memory model checker.

## Measured

Two idle 32 thread cloud machines, AMD EPYC 9B45 (Zen 5) and Intel Xeon Platinum
8581C, Ubuntu 26.04, Clang 21, Release with ThinLTO, 31 workers and the caller.
Every revision was built with the same `sweater_spread_bench`. 10 rounds per
revision, with a rotated order and shuffled rows, under `SCHED_FIFO` 50 and under
default scheduling beside 16 spinning threads ("bg"). Medians, AMD / Intel, under
`SCHED_FIFO` unless marked. Only differences with disjoint ranges over the rounds
count. The columns are the pool that hands each part of a spread to a worker up
front, the heap object with the shared limit, the state on the stack with the
shared limit, and tickets and invites.

| row                                            | parts per worker | heap object    | on the stack   | tickets, invites |
|------------------------------------------------|------------------|----------------|----------------|------------------|
| 10 ms spread right after a 10 us one: threads  |      31.2 / 29.0 |      4.7 / 5.5 |      3.9 / 6.9 |          32 / 32 |
| the same: time of the 10 ms spread             |   0.38 / 0.59 ms |   2.4 / 2.3 ms |   6.3 / 1.8 ms |   0.37 / 0.34 ms |
| allocations per spread                         |                0 |              1 |              0 |                0 |
| empty spread of 32 iterations                  |   11.9 / 13.3 us | 11.7 / 19.1 us | 11.9 / 15.5 us |     2.7 / 3.9 us |
| empty spread of 1024 iterations                |      68 / 121 us | 16.8 / 29.4 us | 12.9 / 17.0 us |     4.5 / 8.2 us |
| outer spread of 4, each running 256 x 20 us    |   5.15 / 5.28 ms | 5.15 / 5.23 ms | 5.15 / 5.27 ms |   0.70 / 0.71 ms |
| nested depth 3, 35 ns leaves                   |      96 / 169 us |    86 / 173 us |    91 / 176 us |       41 / 73 us |
| first fired item after a hold with 4 spreaders |   1.60 / 1.48 us | 3.63 / 5.69 us | 2.82 / 2.71 us |   1.05 / 1.42 us |
| a burst of 8 small spreads                     |      92 / 107 us |    94 / 148 us |    85 / 121 us |       22 / 30 us |
| entries left queued after that burst           |      0.07 / 0.02 |      5.3 / 1.9 |      6.0 / 3.6 |        6.4 / 6.3 |
| spread while every worker is held              |   2.76 / 1.79 us | 2.32 / 1.78 us | 2.22 / 1.64 us |   2.71 / 2.92 us |
| 32 x 20 us from a parked pool, bg              |       75 / 73 us |    205 / 69 us |   327 / 162 us |      205 / 70 us |
| 50 us spread from a parked pool, p99, bg       |       34 / 32 us |    170 / 34 us |   305 / 217 us |      168 / 30 us |
| 12 outside callers: spreads completed per ms   |      43.6 / 42.9 |    47.1 / 46.6 |    47.7 / 46.7 |      48.4 / 47.6 |
| 12 outside callers: one spread, p50            |     147 / 165 us |   158 / 184 us |   174 / 183 us |     241 / 242 us |
| 12 outside callers: one spread, p99            |     836 / 859 us |   648 / 662 us |   648 / 663 us |     421 / 433 us |

The state on the stack with the shared limit is slower than the heap object for a
spread from a parked pool under background load. The tickets and invites bring
both rows back to the level of the heap object on both machines.

## Costs that remain

- **12 outside callers.** The median spread is 1.3 to 1.5 times slower than with
  the heap object, while the pool completes more spreads per ms and the 99th
  percentile is 35% lower. Every spread gets about 2.7 threads, so 12 spreads of
  640 us of work take 240 us each on 32 threads. With the shared limit some spreads
  run alone on their caller and the others finish early. Removing the cost would
  mean sharing the pool unevenly.
- **A spread while every worker is held** costs 0.4 us (AMD) and 1.1 us (Intel)
  more than with the heap object. The caller claims its pieces one at a time, while
  the shared limit makes the heap object run the whole spread in one call. One
  piece per participant would remove the cost on the Intel machine, but the pieces
  keep the spread open to workers that become free in the middle of it.
- **Entries left after a burst** of 8 small spreads are invites to workers that are
  still waking, because the burst returns sooner.
- **80 outside callers** under background load complete 35.8 / 35.1 spreads per ms,
  level with the heap object (35.8 / 36.1) and below the parts per worker (39.1 /
  38.0). About 4400 of 16 000 spreads find no free shared slot, and still fewer
  spreads run alone than with the heap object. Under `SCHED_FIFO`, where all these
  threads compete for 32 hardware threads, the pool completes fewer spreads per ms
  than with the heap object (46.4 / 43.7 against 48.2 / 47.5).
- **A spread from a parked pool under background load on AMD** stays slow: 32 x
  20 us take 205 us, as with the heap object, against 75 us with the parts per
  worker. The cause is not known.
