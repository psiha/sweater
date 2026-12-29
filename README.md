# sweater
#### Humble Outer Dispatch

Cpp still does not have a standard 'parallel work dispatching' solution, AKA a thread pool. I dislike that name however, since unless the API provides access to the underlying threads, a thread pool is but one possible implementation (detail) of a 'parallel work dispatching' library.

Any name involving 'parallel' is a tongue breaker and 'worker' sounds too 'red' hence sweater - legal, portable, machine sweat shops that sweat for you.

(not an actual/official Boost library, simply started as another wannabe proposal)


#### Dependencies

[Functionoid](https://github.com/psiha/functionoid)
[ConfigEx](https://github.com/psiha/config_ex)
[Err](https://github.com/psiha/err) (`fallible_result`, the result of `start_long_task()`; on Windows its `last_win32_error` needs Boost.WinAPI)
[moodycamel::ConcurrentQueue](https://github.com/cameron314/concurrentqueue)


#### Design notes

- [Spreads in the generic pool](docs/spread.md): how a spread's iterations are
  claimed, how idle workers are invited, and the alternatives that were measured.
- [The fire path of the generic pool](docs/fire-path.md): which wakes a fired item
  causes and what they cost.
- [The generic pool on macOS and Windows](docs/platforms.md): its settings there
  and how it compares with the platform's own pool.
- [The benchmark suite](docs/benchmarks.md): the cases that pools are usually compared on,
  built with `-DSWEATER_BENCHMARKS=ON`.
- [Measuring the pool](docs/measuring.md): the method behind the performance
  decisions, its traps, and link-time optimisation of the fire path.
- [AArch64 revisions and the pool's atomics](docs/aarch64.md): what the Armv8.x
  and Armv9 extensions change, and why the library uses none of them directly.
- [Coroutines, fibers and interleaved lookups](docs/coroutines.md): the direction
  for asynchronous APIs and the designs that are not planned.
- [Long tasks](docs/long-tasks.md): work that may block, started next to the
  compute work without holding a compute worker, and how each implementation
  runs it.


#### One item at a time: `spread_each`

`spread_each( shop, count, work, part_scope )` (`spread_each.hpp`) calls
`work( i )` once for every index in `[0, count)` and hands the indices out one at a
time, in increasing order, from a counter that every thread shares (OpenMP's
`schedule(dynamic,1)`, oneTBB with a grain of 1). It suits a few items whose costs
differ a lot; `spread_the_sweat`, which hands out ranges, costs less per item for
many cheap items. It is built on `spread_the_sweat`, so it works on every backend.
On top of a spread it adds:
- Work that throws. A throw does not stop the loop: every index still runs, and
  when all the calls have returned the caller gets the first exception that was
  caught (which one that is depends on timing when several calls throw). For work
  that cannot throw, `spread_each` is `noexcept`, has no code for exceptions, and
  costs one atomic add and one call per index. (GCD's `dispatch_apply` does not
  allow a throw at all.)
- The caller's context. `part_scope( run )` wraps every part of the loop, on
  whichever thread runs it: it can put the caller's thread-local context in
  place, call `run()`, and restore what was there. A hook per thread would not
  do, because the calling thread runs parts too, and a thread waiting for a
  nested spread may run a part of another call.

Loops may nest: each call has its own counter and exception, so a throw inside a
nested loop comes out of its outer item like any other throw.


#### Shared memory between processes

The futex and every primitive built on it take a sharing policy,
`psi::thrd_lite::sharing` (`futex.hpp`): `process_private`, the default, and
`process_shared`. A `process_shared` object lives in memory that several
processes map, each at its own address. It holds no pointer and no handle of
any one process. One process constructs it in place (`std::construct_at`)
before the others use it, and one process destroys it after all of them
stopped using it. The private names (`futex`, `futex_rw_mutex`, `semaphore`,
`futex_barrier`, ...) are aliases of the `process_private` instantiations, and
their generated code is the same as before the policy existed.

| Primitive | Linux | Android | macOS | iOS, tvOS, watchOS, visionOS | Windows | Emscripten |
|---|---|---|---|---|---|---|
| `basic_futex<process_shared>` | yes: futex without `FUTEX_PRIVATE_FLAG` | yes: the same | yes: `__ulock` with `UL_COMPARE_AND_WAIT_SHARED` | from iOS and tvOS 17.4, watchOS 10.4 and visionOS 1.1: `os_sync_wait_on_address` with its shared flags. Not below these deployment targets | yes, emulated: `WaitOnAddress` works only inside one process, so waiters sleep on named kernel semaphores, one per generation of waiters. Every wake wakes all registered waiters | no: processes never share memory |
| `basic_futex_rw_mutex`, `basic_reader_preferring_futex_rw_mutex` | yes, on the shared futex | yes | yes | where the shared futex exists | yes, on the emulation | no |
| `basic_futex_semaphore` | yes, on the shared futex | yes | yes | where the shared futex exists | yes, on the emulation | no |
| `basic_futex_barrier` | yes, on the shared futex | yes | yes | where the shared futex exists | yes, on the emulation | no |
| `spin_lock` | yes, unchanged: a lock free `atomic_flag` is address free | yes | yes | yes | yes | no |
| `robust_mutex` (new) | yes: a robust, process shared pthread mutex (glibc and musl implement it as a robust futex) | no: bionic has no robust mutexes | no: no robust mutexes, and the owner aware `__ulock` locks identify the owner by a thread port that only means something inside one process | no: the same | yes: a named kernel mutex, plus a held flag in the shared state for an owner that dies while nobody else has the mutex open | no |
| `mutex`, `condition_variable` | no, they stay private: glibc would accept `PTHREAD_PROCESS_SHARED`, but macOS does not support it and `SRWLOCK` cannot be shared at all. Use `basic_futex_rw_mutex<process_shared>` as the mutex and a shared futex word as the condition | no | no | no | no | no |
| `rw_mutex`, `reader_preferring_rw_mutex`, `rrw_mutex` | no: `pthread_rwlock` and `SRWLOCK`, for the same reasons, and `rrw_mutex` records its holds per thread. Use `basic_futex_rw_mutex<process_shared>` | no | no | no | no | no |
| `generic_barrier`, the condition variable `semaphore` | no: built on `mutex` and `condition_variable` | no | no | no | no | no |
| `promise`, `future`, `thread` | no: they hold pointers and handles of one process | no | no | no | no | no |

`basic_futex_rw_mutex<process_shared>` is the lock to use in shared memory. The exception is
macOS: its futex uses private system calls (`__ulock_wait()`, `__ulock_wake()`), which a
future version of the system can change or remove. On Windows do not destroy a shared
`futex_rw_mutex` while another process may still be inside a release of it.

Timed waits: `basic_futex::wait_if_equal_for` (on every backend, private and
shared) and `robust_mutex::try_lock_for`. Both measure the timeout on a
monotonic clock (`robust_mutex` falls back to the realtime clock where the C
library has no `pthread_mutex_clocklock`). Waits of either policy may return
spuriously, and callers recheck their condition after every return.

A process that dies:
- while it waits on a futex leaves nothing behind that blocks the others. On
  Windows its registration stays until the next wake, which releases one
  semaphore token nobody takes.
- while it holds a `futex_rw_mutex` (in either mode) or a `spin_lock` leaves it
  held for good, and a reader that dies leaves its count behind: nothing in the
  word says which process holds the lock.
- while it waits on a `semaphore` in debt keeps that debt: the semaphore runs one
  token short afterwards, and its later tokens reach waiters through the wake
  credits.
- before it arrives at a `futex_barrier` leaves the barrier's waiter waiting for
  good.
- while it holds a `robust_mutex` makes the next `lock()` return `owner_died`.
  The new owner repairs the data and calls `make_consistent()` before
  `unlock()`, or the lock becomes `not_recoverable`.
- after it changed a futex word and before its wake returned may leave the
  waiters of that word asleep. On Windows this also covers a process that dies
  inside the wake, after it ended a generation and before it released the
  generation's semaphore. A waiter that must survive such a death waits with
  `wait_if_equal_for` and rechecks the shared state after a timeout.

The layout of a shared object depends only on the platform, the architecture
and the library version. Debug and Release builds, and builds with different
`PSI_SWEATER_USE_CALLER_THREAD` settings, share the same objects. A 32 bit and a
64 bit process share the futex primitives, but not a Linux `robust_mutex`,
because `pthread_mutex_t` differs in size between them.

On Windows the kernel objects live in the `Local\` namespace (one logon
session). Define `PSI_THRD_LITE_KERNEL_OBJECT_NAMESPACE` as `L"Global\\"` to
share them with other sessions, which needs `SeCreateGlobalPrivilege` in the
creating process. The kernel objects get the default security of the process
that creates them, so the processes that share an object run as one user.


#### The number of threads

A shop has as many threads as the process can use CPUs, the calling thread of a spread
included: `thrd_lite::get_hardware_concurrency_max()`. That is the smallest of
- the CPUs of the machine,
- the CPUs that the process may run on (its affinity mask, `taskset`, a cpuset),
- on Linux, its CPU quota (cgroup v1 or v2: `docker run --cpus`, a CPU limit in
  Kubernetes, `CPUQuota=` in systemd), rounded to the nearest whole CPU and at least 1.

It is read once, before the first shop starts its threads. `shop::set_max_allowed_threads()`
changes the number for one shop of the generic pool. More than the number above is a mistake
that debug builds stop at, also where the quota is what makes that number small.

The quota is counted where the CMake option `PSI_SWEATER_DOCKER_LIMITS` is on: by default on
Linux, not on Android. **For present users this is a change:** the option used to be a macro
that was off, so a container with a quota of 2 CPUs on a machine with 64 got a pool for 64
and now gets one for 2. Without a quota nothing changes. `-DPSI_SWEATER_DOCKER_LIMITS=OFF`
brings the old number back.

#### Processes that share the CPUs

Several processes on one machine that each have a pool start more threads than there
are CPUs as soon as two of them spread at once. With `-DPSI_SWEATER_CPU_SHARING=ON` the
generic pool can divide the CPUs between the open spreads of such processes, those that
have started and not ended. The option is off by default, and then nothing of it is
compiled in. The program supplies 8 bytes of memory that all the processes map, filled with
zeros by whoever creates it:

```cpp
// The name carries cpu_sharing::layout: processes that count in another way must not share the word.
int const file{ ::shm_open( name, O_RDWR | O_CREAT, 0600 ) };
::ftruncate( file, sizeof( cpu_sharing::shared_word ) ); // adds zeros; once it has its size nothing changes (macOS then reports EINVAL)
auto & word{ *static_cast<cpu_sharing::shared_word *>( ::mmap( nullptr, sizeof( cpu_sharing::shared_word ), PROT_READ | PROT_WRITE, MAP_SHARED, file, 0 ) ) };

// The CPUs that the processes share, the same number in all of them. If all have the
// same limits (affinity, container), that is thrd_lite::hardware_concurrency_max.
cpu_sharing const sharing{ word, cpus };
shop.share_cpus( &sharing );
// ...
shop.share_cpus( nullptr ); // both can go once the spreads started before this have ended
```

(For a file on a disk or in a full `/dev/shm`, reserve the space first, with
`posix_fallocate()`: the first access ends the process with `SIGBUS` otherwise.)

A new spread gets the CPUs that the open spreads of all the processes leave, or an equal
share of the CPUs if that is more. No spread waits, and nothing has to be done after a
process that was killed or stopped inside a spread: its threads are forgotten after 1 to 2
seconds. Shares are per open spread and not per process: a process with many threads that
spread at once gets as many shares, and its own spreads divide the CPUs also when no other
process has one open. With 16 CPUs and 16 open spreads each new one runs on its caller
alone. Share the word only with processes that you trust to run this code, because each of
them can write to it (a wrong value costs speed, never a result). `cpu_sharing.hpp` says how
nested, awaited and very long spreads are counted.

On Linux, `-DPSI_SWEATER_MACHINE_LOAD_LIMIT=ON` (off by default as well) leaves CPUs to
everything else that runs, with no word to share and nothing to agree on:

```cpp
shop.limit_by_machine_load(); // false if /proc/loadavg cannot be read
```

The kernel counts the threads on the machine that run or wait for a CPU. While fewer than
four threads run besides the pool's own, a spread gets all the CPUs that they leave. While
four or more run, it gets half of the CPUs that they and the busy threads of the pool leave,
so that several programs that limit themselves this way do not all take the same free CPUs.
Spreads of up to four threads are never limited (the first parameter changes the four). One
read of the file, about a microsecond, serves all spreads of the pool for 100 us. What to
know:

- It gives way to programs that do not limit themselves, also when they are less important.
- The count is the whole machine's, and so are the CPUs it is compared with. Do not use it
  in a container with a CPU quota or a set of CPUs of its own.
- The program's own threads that are not workers of the pool count as others.
- Spreads that start within the same 100 us do not see each other's threads when they belong
  to different processes, so for a short time more threads than CPUs can run.

Among processes that can share a word, prefer `share_cpus()`: it counts only the spreads of
the processes that take part, and leaves each new one at least an equal share. With both, a
spread gets the smaller number. A spread that the load limit leaves to its caller alone (only
possible with a minimum of one thread) is not counted in the word.

Measure before switching either on (`sweater_processes_benchmark`, see
[The benchmark suite](docs/benchmarks.md)). A limit saves the time that threads lose when
they take CPUs from each other, but it can also leave a CPU idle that an extra thread would
have used, and programs that do not take part get the CPUs that a limited spread leaves.
Either can cost more than the limit saves.


#### Testing

CI (`.github/workflows`) builds and runs the full test suite on every push/PR across
10 configurations: MSVC (Debug/Release), Clang-CL (Debug/Release), Clang (Debug/Release),
GCC (Debug/Release), Apple-Clang (Debug/Release) — i.e. Windows, Linux, and macOS, each
in both a debug (assertions on) and optimized configuration.

`psi::thrd_lite::monitor` (`threading/monitor.hpp`) bundles a mutex and the condition variable that
announces changes to the state it guards: lock it like a mutex (`with_lock( monitor, fn, args... )`
calls `fn` under the lock and gives its result; it takes whatever `std::scoped_lock` takes), `wait`/`wait_until`/`wait_for` on a
condition checked under the lock, and change the state with `change( fn )` (or under the lock plus
`notify_all()`). It is built on `thrd_lite::mutex` and `thrd_lite::condition_variable`, so it works on
every backend they do; timed waits use the steady clock. It is independent of the thread pool.

Current test targets (`test/`, GoogleTest):
- `sweater_smoke_test` — `sweat_shop` basics (`spread_the_sweat`/`dispatch`/`fire_and_forget`, `bulk_scheduler`).
- `sweater_spread_each_test` — `spread_each` on the shop the build selects and on the
  single-threaded one: every index once, a throw reaches the caller after
  every index has run, nested loops, and the part scope.
- `sweater_long_task_test` — long tasks (`start_long_task`, `long_task`): stop
  requests (also from another thread while the owner waits), waiting for the end of
  the work and of its thread, blocking tasks beside the compute work (hundreds of
  them, below the thread limits of the platform pools, and hundreds that all block on
  one shared object, which start promptly), failed starts, the freeing of a task's
  allocation, a task that would wait for itself, a module unloaded right after its
  task ended, and a process that exits with a task still running in a module's
  static. `sweater_long_task_single_threaded_test` and
  `sweater_long_task_libuv_test` (where libuv is found) run the same tests against
  those two shops.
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
- `sweater_monitor_test` — `psi::thrd_lite::monitor` (`monitor.hpp`): predicate wait, timed wait expiry,
  `notify_one`/`notify_all`/`change`, `with_lock`, spurious-wakeup safety and many waiters.
- `sweater_futex_test` — low-level `psi::thrd_lite::futex` wait/wake, including the
  bitset-targeted `wake_all`/`wait_if_equal` overloads (real filtering on Linux
  `FUTEX_WAIT_BITSET`/`FUTEX_WAKE_BITSET`; a documented no-op elsewhere).
- `sweater_shared_memory_test` — the `process_shared` primitives and `robust_mutex`
  used by separate processes (copies of the test executable) that map one segment
  at different addresses, including processes killed while they hold or wait.
- `sweater_futex_rw_mutex_test` — `futex_rw_mutex`/`reader_preferring_futex_rw_mutex`
  (on macOS they rest on private system calls, see the warning in the header).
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
- `sweater_cpu_sharing_test` — `cpu_sharing` (only with `PSI_SWEATER_CPU_SHARING`): the rule as
  a table, a spread that another process overtakes, counts that are never taken off again,
  processes that spread at once, and that the pool counts every kind of spread while it runs
  and not after it.
- `sweater_machine_load_test` — `machine_load` (only with `PSI_SWEATER_MACHINE_LOAD_LIMIT`): the
  text of `/proc/loadavg` and what is not one, the rule as a table, one read per 100 us, and
  that the pool tells its own threads from others by a file that the test writes.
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
