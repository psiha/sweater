# sweater
#### Humble Outer Dispatch

Cpp still does not have a standard 'parallel work dispatching' solution, AKA a thread pool. I dislike that name however, since unless the API provides access to the underlying threads, a thread pool is but one possible implementation (detail) of a 'parallel work dispatching' library.

Any name involving 'parallel' is a tongue breaker and 'worker' sounds too 'red' hence sweater - legal, portable, machine sweat shops that sweat for you.

(not an actual/official Boost library, simply started as another wannabe proposal)


#### Dependencies

[Functionoid](https://github.com/psiha/functionoid)
[ConfigEx](https://github.com/psiha/config_ex)
[moodycamel::ConcurrentQueue](https://github.com/cameron314/concurrentqueue)


#### Design notes

- [Spreads in the generic pool](docs/spread.md): how a spread's iterations are
  claimed, how idle workers are invited, and the alternatives that were measured.
- [The fire path of the generic pool](docs/fire-path.md): which wakes a fired item
  causes and what they cost.
- [The generic pool on macOS and Windows](docs/platforms.md): its settings there
  and how it compares with the platform's own pool.
- [Measuring the pool](docs/measuring.md): the method behind the performance
  decisions, its traps, and link-time optimisation of the fire path.
- [AArch64 revisions and the pool's atomics](docs/aarch64.md): what the Armv8.x
  and Armv9 extensions change, and why the library uses none of them directly.
- [Coroutines, fibers and interleaved lookups](docs/coroutines.md): the direction
  for asynchronous APIs and the designs that are not planned.


#### Testing

CI (`.github/workflows`) builds and runs the full test suite on every push/PR across
10 configurations: MSVC (Debug/Release), Clang-CL (Debug/Release), Clang (Debug/Release),
GCC (Debug/Release), Apple-Clang (Debug/Release) — i.e. Windows, Linux, and macOS, each
in both a debug (assertions on) and optimized configuration.

`psi::thrd_lite::monitor` (`threading/monitor.hpp`) bundles a mutex and the condition variable that
announces changes to the state it guards: lock it like a mutex, `wait`/`wait_until`/`wait_for` on a
condition checked under the lock, and change the state with `change( fn )` (or under the lock plus
`notify_all()`). It is built on `thrd_lite::mutex` and `thrd_lite::condition_variable`, so it works on
every backend they do; timed waits use the steady clock. It is independent of the thread pool.

Current test targets (`test/`, GoogleTest):
- `sweater_smoke_test` — `sweat_shop` basics (`spread_the_sweat`/`dispatch`/`fire_and_forget`).
- `sweater_rw_mutex_contract_test` — `TYPED_TEST_SUITE`-based consolidation of the
  rw-mutex family's shared behavioral contracts, run once per concrete type instead of
  hand-duplicated per file (`rw_mutex_contract_test.cpp`):
  - `MutexContract` (`rw_mutex`, `futex_rw_mutex`, `reader_preferring_rw_mutex`,
    `reader_preferring_futex_rw_mutex`) — preference-independent mutual-exclusion
    invariants (uncontended try-acquire, shared readers exclude a writer, a writer
    excludes everything, a writer blocks until an existing reader releases).
  - `WriterPreferringContract` (`rw_mutex`, `futex_rw_mutex`) — a new reader is blocked
    once a writer is queued.
  - `ReaderPreferringContract` (`reader_preferring_rw_mutex`,
    `reader_preferring_futex_rw_mutex`) — same-thread nested reads never deadlock
    behind a queued writer (unconditional on every platform); new-reader-admission
    despite a queued writer is trait-gated (`mutex_test_traits.hpp`'s
    `mutex_traits<Mutex>::admits_reader_with_writer_queued`) since it only holds for
    `reader_preferring_rw_mutex` under glibc's NP rwlock-kind extensions — elsewhere
    that name is `rrw_mutex.hpp`'s per-thread hold-collapsing wrapper, which is "still
    writer-preferring underneath", and the test `GTEST_SKIP`s there instead of failing.
  - `GuardContract` (`rw_mutex`, `reader_preferring_rw_mutex`) — RAII guards
    (`rw_lock`/`basic_ro_lock<Mutex>`) and `std::shared_lock`/`std::unique_lock`
    interop; scoped to just these two since they're the only types the guards bind to
    (the futex family is a separate, non-`rw_mutex`-derived hierarchy).
  - `FutexOnlyContract` (`futex_rw_mutex`, `reader_preferring_futex_rw_mutex`) —
    copyability and a mutual-exclusion/progress stress test, kept scoped to just the
    futex pair rather than folded into `MutexContract`: neither `rw_mutex` nor
    `reader_preferring_rw_mutex` had stress coverage before, and a genuinely
    reader-preferring lock under this stress shape's sustained read load can
    legitimately starve a writer, which would hang the test rather than fail it
    cleanly — a deliberate scope decision, not a consolidation byproduct.
- `sweater_rw_preference_test` — type-identity checks for the
  `writer_preferring_rw_mutex`/`reader_preferring_rw_mutex` split specific to glibc's NP
  rwlock-kind extensions (self-skips — compiles to zero tests — elsewhere; the
  behavioral coverage for `reader_preferring_rw_mutex` on those platforms now lives in
  `sweater_rw_mutex_contract_test` above).
- `sweater_monitor_test` — `psi::thrd_lite::monitor` (`monitor.hpp`): predicate wait, timed wait expiry,
  `notify_one`/`notify_all`/`change`, spurious-wakeup safety and many waiters.
- `sweater_futex_test` — low-level `psi::thrd_lite::futex` wait/wake, including the
  bitset-targeted `wake_all`/`wait_if_equal` overloads (real filtering on Linux
  `FUTEX_WAIT_BITSET`/`FUTEX_WAKE_BITSET`; a documented no-op elsewhere).
- `sweater_futex_rw_mutex_test` — `futex_rw_mutex`/`reader_preferring_futex_rw_mutex`
  (bleeding-edge, `__ulock`-based on Apple — see that header's own design-doc comment on
  why this isn't a production path there).
- `sweater_shop_stress_test` — `sweat_shop` dispatch/thread-pool adversarial coverage:
  a burst-enqueue test (fire-and-forget a batch of work, then confirm it all
  completes via `wait_until_idle()` before the shop goes out of scope — see the note
  below on why the shop's destructor alone cannot be relied on for this), a
  concurrent-producer stress test (many threads hammering
  `fire_and_forget`/`dispatch`/`spread_the_sweat` on one shared shop), and a test
  documenting that `in_flight_count()`/`wait_until_idle()` are tracked by a single
  process-wide counter, not one per shop (a shop with no work of its own can still
  observe, and wait on, a completely unrelated shop's in-flight work). Writing the
  concurrent-producer test surfaced a real bug (now fixed): the generic (Linux) impl's
  `spread_the_sweat` incremented that process-wide counter once per dispatched work part
  but never decremented it (spread's own completion barrier already makes it synchronous,
  so it was never meant to be tracked there at all) — a permanent leak that would
  eventually make `wait_until_idle()` return false forever. See `work_added_untracked()`
  in `impls/generic.hpp`/`generic.cpp`.
- `sweater_nested_spread_test` — `spread_the_sweat` on a generic pool that already has
  work (built where the generic pool is the library's implementation): free workers
  join a spread started from one of the pool's own workers; every worker spreading at
  the same time completes with each iteration run exactly once; with the rest of the
  pool held, a worker (or a thread outside the pool) runs its spread by itself and
  returns, and spreading over and over in that state leaves nothing queued behind; a
  single free worker joins a spread started from a held one; spreads from outside the
  pool and spreads from its workers running at the same time each run every iteration
  exactly once.
- `sweater_libuv_test` — optional, only built when libuv headers/library are found.

**The iterations of `spread_the_sweat` do not all run on the calling thread — also
when the call is made from inside work running on the pool.** On the generic
implementation a spread started from one of the pool's own workers (a nested spread)
is shared with the workers that are free, and the caller waits for the iterations they
run. Work passed to a nested spread must therefore follow the same rules as work passed to any other spread: it cannot rely on
thread-local state of the caller, and it must not take a lock the caller holds. That
includes the read side of `rw_mutex` and of `rrw_mutex`: `rrw_mutex` recognises a
recursive read by the thread that holds the lock, an iteration on another thread is a
new reader, and a new reader waits behind a queued writer, which waits for the caller,
which waits for the iteration. A loop that is too small to be worth sharing can say so
with `parallelizable_iterations_count`: when that leaves a single part, the caller runs
all of it.

**`shop::~shop()` does not drain fire_and_forget work on every backend.** The
generic (Linux) implementation owns a joinable worker-thread pool whose loop
drains its queue to empty before honoring shutdown, so destroying a shop there
happens to wait for already-enqueued work as a side effect. `windows.hpp`'s and
`apple.hpp`'s shops are explicitly *stateless* and submit `fire_and_forget` work
to the OS's shared, process-wide thread pool (Windows Thread Pool API / GCD's
global dispatch queue) — there is no per-shop thread to join, so destroying the
shop does not wait for anything there. Always call `wait_until_idle()` (or track
completion yourself) before relying on `fire_and_forget` work having finished;
do not rely on a shop's destructor or end-of-scope for this.

All of the above are green on every CI platform as of this writing. The rw-mutex family
in particular has been additionally stress-tested well beyond CI's single pass: repeated
`--gtest_repeat` runs (dozens of iterations) and separate process-spawn runs (tens of
runs) on both WSL/Linux and real Apple hardware, specifically to catch intermittent
concurrency bugs that a single green run can miss — two such bugs were in fact found and
fixed this way (see the `futex_rw_mutex` commit history).
