# Design of the generic pool

For somebody who changes the pool. This page has the ideas and the reasons; the comments in
`impls/generic.cpp` have the protocols and the memory orders. [The guide](guide.md) explains how to use the
pool.

- [Terms](#terms)
- [A spread from start to end](#a-spread-from-start-to-end)
- [How workers learn of a spread](#how-workers-learn-of-a-spread)
- [Nested spreads](#nested-spreads)
- [Awaited spreads](#awaited-spreads)
- [Fired items](#fired-items)
- [Spinning and sleeping](#spinning-and-sleeping)
- [Rejected designs](#rejected-designs)
- [Platform decisions](#platform-decisions)
- [Similar mechanisms](#similar-mechanisms)


## Terms

The terms of [the guide](guide.md#terms), and:

| Term               | Meaning                                                                                                             |
|--------------------|---------------------------------------------------------------------------------------------------------------------|
| **participant**    | a thread that runs chunks of a spread: the caller or a worker that joined                                           |
| **claim**          | one atomic step with which a participant takes the next chunk                                                       |
| **spread slot**    | an object of the shop that stands for one open spread at a time. Queue entries point to slots, never to spreads     |
| **state word**     | the one word of a slot through which workers join and leave and the spread is closed                                |
| **workers wanted** | how many more workers may join a spread                                                                             |
| **ticket**         | the queue entry of a slot with which busy workers find the spread when they run out of work; at most one for a slot |
| **invite**         | a queue entry for one chosen idle worker, together with a signal that wakes it                                      |
| **idle**           | a worker without work, either **spinning** (it looks for work) or **sleeping** (in the system)                      |
| **leapfrogging**   | a waiting caller runs chunks of the spreads that are nested in its own                                              |


## A spread from start to end

**Chunks are claimed, not handed out.** The iterations stay in one place, and every participant claims the
next chunk when it has finished one. So slow cores, other programs and late workers balance out, and the
caller finishes the loop alone if nobody joins. It waits only for chunks that were claimed.

**Chunks shrink.** With chunks of one size the last ones are too large, and the caller waits for whoever has
the last one. Three halving rounds each cut half of what is left into one chunk for each participant. A last
round cuts the rest into twice as many. The first chunk is half of a participant's share of the loop, the
last a sixteenth, and each participant claims about five. This is the factoring of
[Hummel, Schonberg and Flynn](https://doi.org/10.1145/135226.135232).

**Chunks have owners.** Chunk `i` of a halving round belongs to participant `i` (the caller is 0, worker `k`
is `k + 1`). A participant takes its own chunk of a round first, then those that nobody has taken. A program
that runs over the same data again and again then finds most of it in the caches of the same cores. A round
has owners only if it, and every round before it, has a chunk for each participant: otherwise the threads
with low numbers would run a chunk in every round. Above 64 participants there are no owners.

**The state is on the caller's stack.** So a spread allocates nothing. A worker must therefore never touch a
spread that has returned. It reaches the state only through the slot:

1. The caller takes a free slot and opens it.
2. A worker joins with one compare-and-swap on the state word, which fails when the spread is closed or has
   all the workers it wants.
3. Whoever claims the last chunk closes the slot. From then on nobody can join.
4. The caller waits until every worker that joined has left, and returns.

A queue entry that is older than the spread finds the slot closed, or open for a later spread, which it may
join.

A worker has four slots of its own, one for each level of nesting. All other threads share 64, and so do
awaited spreads. A spread that finds no free slot runs on its caller alone (`events::spread_without_slot()`
reports it).


## How workers learn of a spread

There are three ways, because workers can be in three states:

- **Spinning workers** watch one word of the shop. A spread that wants workers writes its slot there, and
  one cache line reaches all of them at once.
- **Sleeping workers** are invited. The caller invites one, and each invited worker invites up to two more,
  so that the wakes form a tree. It invites them *before* it joins: a joined worker holds the caller up, and
  it can lose its core to the very worker that it wakes.
- **Busy workers** find the ticket when they look for work. A worker that takes it while more are wanted
  puts it back.

Queue entries cannot be withdrawn, so their number matters. There is at most one ticket for each slot and
about one invite for each worker, however many spreads there are.

**Two exceptions to the tree of invites.**

- On x86, a spread that finds the whole pool asleep invites all the workers it wants at once: in a tree the
  last ones come several wakes late. On Apple silicon the workers fall asleep between the spreads of a
  burst, and the same rule makes bursts slower.
- A spread invites nobody while an invite and the ticket of its slot are still queued and the spread before
  it in the slot ran alone. The worker on its way joins whatever is open when it comes. Otherwise a thread
  that spreads over and over would pay for a wake each time. The spread marks the state word, so that this
  worker knows that it has to invite the others.


## Nested spreads

- **The enclosing spread goes first.** A nested spread leaves the idle workers alone while the enclosing one
  wants at least as many workers as are idle. Its ticket is queued, so workers that run out of work still
  join it. Its caller tests again after each chunk. Without this rule small inner loops take the workers
  that the large chunks of the outer loop were meant for.
- **A caller that is alone claims more at a time.** While no worker is idle and nobody has joined, its
  claims double, up to the shares of four participants. This happens only if its first chunk took less than
  5 us, because a worker that becomes free must not find everything claimed.
- **A caller that waits helps with nested spreads.** While it waits for a worker, it runs chunks of the
  spreads that such a worker opened inside a chunk of its own spread. It never takes other queued work: that
  could wait for a lock that this thread holds. Each waiting thread goes only deeper into its own tree, so
  no cycle of waits can form.


## Awaited spreads

`spread_async()` is the same spread with its state in the coroutine's frame. When the awaiting thread has no
chunks left and workers are still in, the coroutine suspends, and the last worker to leave resumes it. It
always takes a shared slot, because the coroutine may go on on another thread.

On the other implementations all awaitables are built on one call: `submit_raw<fn>( context )`, which queues
a function and a pointer. An awaited spread submits one for each thread, and the participants claim chunks
from a counter. On the generic pool a call that a worker submits goes to its own queue without a signal,
like a yield.

`coroutine_awaiters.hpp`, `queues/`, `detail/` and `threading/read_recursion_registry.hpp` are internal.


## Fired items

`fire_and_forget()` puts the item into the queue of one worker and signals that worker. The next item goes
to the same worker as the last one as long as that worker runs nothing and has at most two signals waiting.
Otherwise it goes to an idle worker, or to the next one in turn.

A signal to a sleeping worker is a system call, and most of the cost of a fired item is the number of wakes
that it causes. But an item must not wait behind a busy worker while others sleep. Four rules see to that:

1. Items are not given to a worker that runs one if another worker is idle.
2. A thread that queues an item behind a busy worker wakes an idle one.
3. A worker that is about to run an item, and has another signal waiting, wakes idle workers for the items
   that are still queued, at most four. A worker that was woken by rule 2 or 3 does the same.
4. A worker that has just woken passes the wake on along a binary tree of the workers, while more than one
   item is in the shop.

Rule 3 is needed beside rule 4, because a busy worker in the tree passes nothing on. Rule 3 stops at four,
because one worker finishes a hundred tiny items in less time than the first wake takes.


## Spinning and sleeping

A worker looks for work for a while before it sleeps, because a wake through the system takes many times
longer than one through a cache line. The [tuning page](tuning.md#spinning-priorities-and-binding) has the
counts.

- On x86 an idle worker yields its core every 32 rounds. On a machine with other load a spinning worker
  otherwise keeps the core that a woken worker of the same pool waits for. The caller of a spread does not
  yield: it would lose its core to the other program.
- On x86 a caller from outside the pool sleeps early when the shop holds more items than it has threads.
  Many callers that spin take the CPUs from the workers they wait for.
- The set of idle workers is spread over several cache lines, four workers to each, because spinning workers
  leave it at the same moment.
- The count of items changes all the time and has a cache line of its own, away from the values that are
  only read.


## Rejected designs

Most of these were built and measured; the last two were rejected for the reason given.

| Design                                                        | Why not                                                                                        |
|---------------------------------------------------------------|------------------------------------------------------------------------------------------------|
| One part of the loop for each worker, given out at the start  | a nested spread gets no other workers, and one slow core delays the whole loop                 |
| Chunks of one size                                            | too large at the end, or too many claims                                                       |
| Chunk sizes computed from what is left, with compare-and-swap | small spreads pay for the contention                                                           |
| Chunks without owners                                         | repeated passes over the same data miss the caches                                             |
| One range for each participant, with stealing                 | better for repeated passes over large data, slower for small spreads                           |
| The state in an allocated, reference counted object           | an allocation for each spread and one more shared counter                                      |
| A list of open spreads that woken workers search              | needs a way to keep entries alive and a rule for fairness, and changes the path of fired items |
| One queue entry for each invited worker and a common limit    | entries of finished spreads use the limit up, and the next long spread gets few workers        |
| Only the ticket, no invites                                   | workers arrive one after another                                                               |
| No invite while any invite of the slot is queued              | on a loaded machine the queued one may wait for a core for a long time                         |
| A joined worker wakes the others                              | it can lose its core to them while the caller waits for it                                     |
| No wake tree for fired items                                  | a burst that is fired at a sleeping pool spreads out more slowly                               |
| Rule 4 only while more than one item is *queued*              | reading the length of the queue costs every woken worker cache misses                          |
| Running any queued work while waiting                         | that work can need a lock which the waiting thread holds                                       |
| Fibers                                                        | thread-local state, sanitizers and debuggers do not follow them                                |


## Platform decisions

**Limit of the queue.** On Android and on Apple's embedded systems each worker has at most 4096 queued
items, to bound the memory. Elsewhere there is no limit: a thread that repeats `fire_and_forget()` until it
succeeds, and holds the workers meanwhile, would never return.

**AArch64.**

- The spin hint is `yield`. `isb` lasts much longer, but brings no clear gain for the same time spent
  spinning. `wfe` oversleeps short waits.
- A thread that queues an item behind a busy worker, and that worker, must not both miss each other. Each
  side stores, then loads, with a sequentially consistent fence in between. The form without a fence was
  measured and is not faster.
- Compilers for Linux call functions that choose the atomic instructions at run time (outline atomics), and
  Apple's targets have the newer instructions always. `-march=armv8.2-a` inlines them on Linux, for a gain
  that is small or none. The library itself detects no processor features.

**Long tasks** run on the pool of the system where there is one, because it keeps its threads for the next
task. On Windows the callback is marked as long, or the pool adds threads too slowly for tasks that wait on
the same object. On Apple systems each task has a serial queue on a global queue that may start more threads
than there are CPUs. A task is over only when its thread has left the code of the module, not when it has
set a flag.


## Similar mechanisms

| System                                                                                                                                 | What is similar                                                                           |
|----------------------------------------------------------------------------------------------------------------------------------------|-------------------------------------------------------------------------------------------|
| [libdispatch](https://github.com/apple-oss-distributions/libdispatch/blob/main/src/apply.c) `dispatch_apply`                           | the caller takes part, iterations are claimed from a counter, late workers find nothing   |
| [Chromium](https://github.com/chromium/chromium/blob/main/base/task/thread_pool/job_task_source.cc) `PostJob`                          | one queue entry for each job, queued again while more workers are wanted, like the ticket |
| [OpenXLA](https://github.com/openxla/xla/blob/main/xla/backends/cpu/runtime/work_queue.h) `Worker::Parallelize`                        | workers bring further workers, in a binary tree                                           |
| [Halide](https://github.com/halide/Halide/blob/main/src/runtime/thread_pool_common.h)'s runtime                                        | idle workers look through a list of jobs                                                  |
| [oneTBB](https://github.com/uxlfoundation/oneTBB/blob/master/src/tbb/private_server.cpp)                                               | each woken thread wakes at most two more                                                  |
| Java's [`ForkJoinPool`](https://github.com/openjdk/jdk/blob/master/src/java.base/share/classes/java/util/concurrent/ForkJoinPool.java) | a thread that waits runs work that belongs to what it waits for                           |

Leapfrogging is from Wagner and Calder, *Leapfrogging: a portable technique for implementing efficient
futures* (1993).
