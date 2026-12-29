# Coroutines, fibers and interleaved lookups

This document records why the blocking spread stays the core of sweater, what an
asynchronous layer would look like, and why some related designs are not planned.

## Direction

- **The blocking spread and fire and forget stay the core.** C++20 coroutines are
  an integration layer on top of the pool, not a replacement for it.
- **`shop::submit_raw<fn>( context )`** (every shop) queues one call of `fn( context )`
  and says whether it did; it is the one primitive that the shared awaiters in
  `coroutine_awaiters.hpp` are built on. The function is a template argument, so a
  pointer-sized context is all that travels: Grand Central Dispatch and the Windows
  thread pool are handed it as it is, and nothing is allocated. The single-threaded
  shop has no workers and always returns false. The libuv shop allocates a work
  request for every call, and a call from a thread other than the loop's reaches the
  pool through the loop thread, so the loop has to be running.
- **`shop::schedule()`** (every shop) is an awaitable that queues a `submit_raw` call which
  resumes the awaiting coroutine on a worker. A `coroutine_handle` is one pointer,
  so the item fits the small buffer of the work item and allocates nothing. A hop
  from one of the pool's workers goes to that worker's own queue, without a signal
  (a yield): fired like other items, the hops of many workers would all queue on
  the one worker that the fire path picks. If the
  shop has no workers (the single-threaded one) or the item cannot be queued, the
  coroutine continues on the calling thread.
- **`shop::spread_async()`** (every shop) is the awaitable spread. Grand
  Central Dispatch, the Windows thread pool, libuv and the single-threaded shop share one
  awaiter (`counted_spread_awaiter`): one `submit_raw` call per worker besides the
  awaiting thread, chunks claimed from a counter, and the participant that finishes
  last resumes the coroutine. The state is in the coroutine's frame (the Windows
  pool still allocates its own work item per call). The coroutine resumes only
  after every queued call has started, also when the others have already run all
  chunks. On the generic pool the state lives
  in the awaiter, in the frame of the awaiting coroutine, as the blocking spread
  keeps it on the caller's stack, so nothing is allocated. The awaiting thread runs
  pieces like any caller. When it has none left and helpers are still running
  pieces, it hands the coroutine to the slot and returns, and the helper that
  leaves last resumes the coroutine on its own thread. A coroutine that waits this
  way holds no thread, so spreads awaited inside the pieces of other spreads never
  block a worker. It always takes a shared slot: the coroutine may move to another
  thread, and a worker's own slots belong to the spreads it waits for itself.
  On libuv the coroutine goes on on a pool worker, not on the loop thread, and a
  spread awaited off the loop thread needs the loop to be running.
- **`shop::when_all()`** (every shop) runs several callables and resumes the
  coroutine when all of them have returned, with a tuple of their results. It is
  `spread_async()` over the children, one iteration each, so its state and the
  results live in the awaiter and sweater allocates nothing (libuv's work requests
  aside). A throw does not stop the
  other children: once all of them have returned, the first exception that was
  caught is rethrown.
- **Boost.Outcome's coroutine tasks** (`outcome_tasks.hpp`, with
  `PSI_SWEATER_WITH_OUTCOME`): a `lazy<T>` or `atomic_lazy<T>` task awaits
  `schedule()`, `spread_async()` and `when_all()` like any coroutine, and
  `block_on()` runs one on the shop for a thread that is not a coroutine (every
  shop but libuv; the calling thread must not be one of the shop's workers). The
  coroutine that drives the task has its frame on the blocked thread's stack, so
  only the task's own frame is allocated. An eager task must end on the thread
  that awaits it: Outcome hands it its awaiter without synchronising with its end.
- **A `std::execution` `parallel_scheduler` backend** (P2079R10, backend interface in
  P3804R2) maps onto fire and spread: its three functions receive storage that the
  caller allocated in advance. It would be a later adapter.

## Frames and switches

- A stackless coroutine switch costs about two function calls, and the cost that
  matters is the allocation of the frame. A frame from the heap costs about 20 ns
  with the Windows runtime and about 5 ns with glibc.
- Heap elision of frames is reliable only with Clang. With Clang 20's
  `[[clang::coro_await_elidable]]` a chain of three coroutines goes from 101
  allocations to none, but only when the callees can be inlined. GCC elides none.
- A promise `operator new` that carves frames from a buffer of the caller works with
  every compiler.

- **`psi::sweater::interleave<G>()`** (`interleave.hpp`, header only, no pool) runs
  many independent lookups on one thread with up to G of them in flight. Each
  lookup is a coroutine that prefetches the line it needs next and switches to the
  lookup that has waited longest (a tail call). The frames come from G slots in
  the stack frame of `interleave()`, so a lookup allocates nothing. It composes
  with a spread whose pieces each interleave their own share of the keys. Its
  benchmark is `sweater_interleave_bench`.

## Not planned

- **A helping join that runs any queued work** while a caller waits. Work in a
  piece may hold a lock that the waiting caller or other pieces wait for, so
  running unrelated work on a waiting thread can deadlock. A caller runs the
  pieces of its own spread and of the spreads nested in it (see `spread.md`).
- **Fibers.** A switch costs about 9 ns, but thread-local state moves with a
  fiber: sweater's registry of recursive reads, per-thread allocator heaps and
  `errno` are keyed by thread, and sanitizers and debuggers cope poorly.
- **Adopting a coroutine fork-join runtime** such as libfork or TooManyCooks, which
  lead public fork-join benchmarks, would replace the core of sweater.

## Interleaved lookups, measured

Many independent lookups on one thread, with a prefetch before each likely miss,
on AMD Zen 4 (Clang 23 and GCC 16) and Apple M4 Pro (Clang 23 and Apple Clang),
on loaded machines.

- Beyond the last level cache, interleaving pays. For a binary search over 2 GB
  on Zen 4, group prefetching is about 5.4 times and coroutines about 3.1 to 3.5
  times faster than the faster sequential search on that machine.
- Coroutines reach 60 to 75% of hand written group prefetching on x86 with Clang
  and 45 to 60% with GCC. Hand written state machines per slot do better than
  coroutines when the lookups take different numbers of steps.
- Inside the cache coroutines are 2 to 6 times slower than the sequential loop, so
  any use needs a size threshold. On the M4 coroutines gain nothing on hash table
  probes at any size, likely because the core already overlaps independent
  misses.
- Compare a gain only with the faster of a branchy and a branch free sequential
  search on each machine. Which one is faster depends on the processor, and a
  compiler can turn a branch free select into a branch that mispredicts, which
  inflates the apparent gain about twofold.
- The bandwidth limit with every core interleaving at once has not been measured.
