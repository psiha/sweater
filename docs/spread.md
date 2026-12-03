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
count.

| row                                       | heap object    | state on the stack |
|-------------------------------------------|----------------|--------------------|
| allocations per spread                    |              1 |                  0 |
| empty spread of 1024 iterations           | 18.0 / 21.2 us |     11.9 / 13.6 us |
| nested depth 2, 35 ns leaves              | 21.5 / 26.2 us |     17.0 / 23.6 us |
| nested depth 4, 35 ns leaves, bg          |   567 / 823 us |       135 / 186 us |
| spread while every worker is held         | 2.33 / 3.30 us |     2.23 / 2.98 us |
| 1 MiB loop, speedup over one thread (AMD) |            5.2 |                6.7 |

Both columns still invite workers through one queue entry per helper, with a limit
on the outstanding entries that all spreads of the pool share. With that scheme,
the state on the stack makes a spread from a parked pool slower under background
load: 32 iterations of 20 us take 326 / 200 us against 206 / 77 us, and a 50 us
spread has a 99th percentile of 303 / 268 us against 233 / 36 us.
