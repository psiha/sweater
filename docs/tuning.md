# Tuning

The defaults suit most programs. Change something only when a measurement of your own program shows a gain
([how to measure](measuring.md)).

- [Own pool or the system's pool](#own-pool-or-the-systems-pool)
- [The number of threads](#the-number-of-threads)
- [Build options](#build-options)
- [Spinning, priorities and binding](#spinning-priorities-and-binding)
- [Unequal cores](#unequal-cores)
- [Processes that share the CPUs](#processes-that-share-the-cpus)
- [Event functions](#event-functions)
- [Link-time optimisation](#link-time-optimisation)


## Own pool or the system's pool

Windows and Apple builds use the pool of the system unless `PSI_SWEATER_IMPL=generic` selects sweater's own.

| Prefer the generic pool when                                   | Prefer the system's pool when                                                       |
|----------------------------------------------------------------|-------------------------------------------------------------------------------------|
| loops are short, frequent or nested, and their latency matters | work comes seldom: the generic workers spin for a moment before they sleep          |
| you need the calls and counts on this page                     | other libraries of the program use the system's pool, so that all share its threads |
| hundreds of long tasks run at the same time                    | very many tiny items are fired one by one on macOS                                  |

`sweater_platform_bench` compares the two on your machine.


## The number of threads

`thrd_lite::get_hardware_concurrency_max()` gives the number of CPUs that the process can use: the smallest
of

- the CPUs of the machine (Windows never runs ordinary threads on the low-power cores that it keeps parked:
  those do not count),
- the CPUs that the process may run on (its affinity mask, `taskset`, a cpuset),
- on Linux, its CPU quota (cgroup v1 or v2: `docker run --cpus`, a CPU limit in Kubernetes, `CPUQuota=` in
  systemd), rounded to the nearest whole CPU and at least 1.

A generic shop has that many threads, and the caller of a spread is one of them: with 12 CPUs
`number_of_workers()` returns 12, and the shop starts 11 threads. The number is read once, before the first
shop starts its threads. Later changes are not followed; `read_cpu_limits()` reads the limits again.

- `PSI_SWEATER_DOCKER_LIMITS` turns the quota on. It is on by default on Linux and off on Android. Without
  it a container with a quota of 2 CPUs on a machine with 64 gets a pool for 64, which the kernel then stops
  for most of the time.
- `set_max_allowed_threads( n )` changes one generic shop, which must have no work at that time. All its
  threads end and new ones start, without the priorities and bindings that you set. More than the number
  above is an error (an assertion in debug builds).
- On Arm (except Windows), Android and Apple systems the count is an 8 bit number: at most 255.


## Build options

CMake options:

| Option                                | Default                                  | Meaning                                                                         |
|---------------------------------------|------------------------------------------|---------------------------------------------------------------------------------|
| `PSI_SWEATER_IMPL`                    | empty: by the system                     | `generic`, `windows`, `apple`, `libuv` or `single_threaded`                     |
| `PSI_SWEATER_DOCKER_LIMITS`           | `ON` on Linux, not Android               | the CPU quota counts as a limit of the CPUs                                     |
| `PSI_SWEATER_CPU_SHARING`             | `OFF`                                    | builds `shop::share_cpus()` (generic pool)                                      |
| `PSI_SWEATER_MACHINE_LOAD_LIMIT`      | `OFF`                                    | builds `shop::limit_by_machine_load()` (generic pool, Linux)                    |
| `PSI_SWEATER_LIBUV_INCLUDE_DIR`       | empty: it is searched for                | the folder of `uv.h`, for a program that brings its own libuv                   |
| `PSI_SWEATER_WITH_OUTCOME`            | `OFF`                                    | `dispatch_outcome()` and `outcome_tasks.hpp`                                    |
| `PSI_SWEATER_OUTCOME_STANDALONE`      | `ON`                                     | downloads Outcome; `OFF` uses the one of your Boost                             |
| `PSI_SWEATER_FORCE_CONDVAR_SEMAPHORE` | `OFF`                                    | a semaphore with a condition variable instead of a futex                        |
| `PSI_SWEATER_STRICT_WARNINGS`         | `ON` if sweater is the top level project | strict warnings as errors for sweater's own files                               |
| `PSI_SWEATER_MODULE`                  | `OFF`                                    | the target `psi::sweater_module` for `import psi.sweater;` (Clang and clang-cl) |
| `SWEATER_BENCHMARKS`                  | `OFF`                                    | [the benchmark suite](benchmarks.md)                                            |

Macros. **Every source file of the program, and the library, must see the same values**, because they change
the layout of the classes: set them for the whole build, not in one file.

| Macro                                   | Default                            | Meaning                                                                                                  |
|-----------------------------------------|------------------------------------|----------------------------------------------------------------------------------------------------------|
| `PSI_SWEATER_USE_CALLER_THREAD`         | `true`                             | the pool starts one worker less, because the caller of a spread works too; with `false` one for each CPU |
| `PSI_SWEATER_USE_PARALLELIZATION_COST`  | `true`                             | `parallelizable_iterations_count` has an effect                                                          |
| `PSI_SWEATER_SPIN_BEFORE_SUSPENSION`    | `true`                             | idle workers and waiting callers spin before they sleep                                                  |
| `PSI_SWEATER_EXACT_WORKER_SELECTION`    | `true`                             | each worker has a semaphore of its own, so that an idle one can be picked; with `false` all share one    |
| `PSI_SWEATER_MAX_HARDWARE_CONCURRENCY`  | 0: no fixed limit; phones have one | an upper limit known at compile time; 1 selects the single-threaded implementation                       |
| `PSI_THRD_LITE_KERNEL_OBJECT_NAMESPACE` | `L"Local\\"`                       | see [shared memory](threading.md#memory-shared-between-processes)                                        |


## Spinning, priorities and binding

These are members of the generic shop.

- `worker_spin_count` and `caller_spin_count` (static, for all shops) say how long an idle worker looks for
  work and how long the caller of a spread waits for the others before they sleep. One round is eight spin
  hints of the processor. The defaults are 300 for a worker on x86, 1000 on Arm and 100 000 on Android, and
  100 000 for a caller. A longer spin starts the next loop sooner and costs CPU time while the pool is idle;
  0 sleeps at once.
- `set_priority( priority )` sets the priority of all workers. It returns `false` if the system refuses: on
  Linux a higher priority needs a privilege.
- `bind_worker( index, mask )` and `bind_worker_to_cpu( index, cpu )` tie a worker to CPUs. macOS cannot do
  that. Usually the scheduler of the system does better: a bound worker cannot move away from a busy CPU.
- `number_of_items()` is the number of items in the shop at the moment. A spread counts while a caller from
  outside the pool runs its chunks, but not one that a worker started. Queue entries that belong to spreads
  count too, also for a moment after the spread has returned.


## Unequal cores

There is no option for processors with fast and slow cores, and none is needed: chunks are claimed, so a
slow core claims fewer of them. Most other runtimes balance in the same way and do not weigh the cores.

- [Intel](https://www.intel.com/content/www/us/en/developer/articles/guide/12th-gen-intel-core-processor-gamedev-guide.html)
  advises against binding threads to one kind of core.
- [Apple](https://developer.apple.com/documentation/apple-silicon/tuning-your-code-s-performance-for-apple-silicon)
  offers no binding, only a quality of service, which is a hint.
- [Windows](https://learn.microsoft.com/en-us/windows/win32/procthread/quality-of-service) may keep threads
  with a low quality of service on slow cores.
- [Linux](https://docs.kernel.org/scheduler/sched-capacity.html) knows the capacity of each CPU on such
  machines and places threads by it.


## Processes that share the CPUs

Several processes that each have a pool start more threads than there are CPUs as soon as two of them spread
at once. The threads then take the CPUs from each other, and a loop waits for its slowest thread. The
generic pool has two limits against that. Both are off by default and then not compiled in. Neither limits
fired items and long tasks, and neither lets a spread wait: its caller always runs.

|                   | `share_cpus()`                                                    | `limit_by_machine_load()`                                              |
|-------------------|-------------------------------------------------------------------|------------------------------------------------------------------------|
| For               | your own processes, which can map a common piece of memory        | a program beside others that it does not know                          |
| Knows about       | the open spreads of the processes that take part                  | every thread that runs or waits for a CPU                              |
| A new spread gets | the CPUs that the others leave, or an equal share if that is more | the CPUs that are left while few other threads run, else half of them  |
| Costs             | changes of a shared word at the start and end of a spread         | one read of `/proc/loadavg`, about a microsecond, at most every 100 us |
| Systems           | all that have the generic pool                                    | Linux                                                                  |

With both, a spread gets the smaller number. Among processes that can share a word, prefer `share_cpus()`:
it leaves each spread at least an equal share.

**Measure before you switch either on**, for example with
[`sweater_processes_benchmark`](benchmarks.md#several-processes-at-once). A limit can also leave a CPU idle
that one more thread would have used, and programs that do not take part get the CPUs that a limited spread
leaves.

### `share_cpus()`

The program supplies 8 bytes of memory that all processes map, filled with zeros:

```cpp
psi::sweater::cpu_sharing::shared_word * map_shared_word( char const * const name ) noexcept
{
    using word = psi::sweater::cpu_sharing::shared_word;
    int const file{ ::shm_open( name, O_RDWR | O_CREAT, 0600 ) };
    if ( file < 0 )
        return nullptr;
    // A new object gets its size here, filled with zeros. macOS refuses to set the size again.
    struct stat status;
    bool const has_size{ ( ::ftruncate( file, sizeof( word ) ) == 0 ) || ( ( ::fstat( file, &status ) == 0 ) && ( status.st_size > 0 ) ) };
    void * const memory{ has_size ? ::mmap( nullptr, sizeof( word ), PROT_READ | PROT_WRITE, MAP_SHARED, file, 0 ) : MAP_FAILED };
    ::close( file );
    return ( memory != MAP_FAILED ) ? static_cast<word *>( memory ) : nullptr;
}
```

```cpp
// The layout is part of the name: programs that count in another way must not share the word.
auto const name{ "/my_programs_cpus_" + std::to_string( psi::sweater::cpu_sharing::layout ) };
```

```cpp
// The number of CPUs that the processes share: the same in all of them.
psi::sweater::cpu_sharing const sharing{ word, psi::thrd_lite::get_hardware_concurrency_max() };
pool.share_cpus( &sharing );
```

```cpp
pool.share_cpus( nullptr ); // the word and the object may go once the spreads that started before this have ended
```

- The shares are for open spreads, not for processes. A process with many threads that spread at once gets
  as many shares, and its spreads also divide the CPUs when no other process has one open. With 16 CPUs and
  16 open spreads a new one runs on its caller alone.
- After a process that was killed or stopped inside a spread nothing has to be repaired: its threads are
  forgotten after 1 to 2 seconds. A spread that runs longer than that is forgotten as well.
- Share the word only with processes that you trust. Each can write to it. A wrong value costs speed, never
  a result.
- In a file on a disk, or in a full `/dev/shm`, reserve the space first (`posix_fallocate()`), or the first
  access ends the process with `SIGBUS`.

`cpu_sharing.hpp` says how nested, awaited and very long spreads are counted.

### `limit_by_machine_load()`

```cpp
bool const limited{ pool.limit_by_machine_load() }; // false if /proc/loadavg cannot be read
```

The kernel counts the threads of the whole machine that run or wait for a CPU. While fewer than four run
besides the workers of the pool, a spread gets all the CPUs that they leave. While four or more run, it gets
half of what they and the busy workers leave, so that several programs that limit themselves do not all take
the same free CPUs. A spread always gets its first four threads. The argument changes the four, and 0
switches the limit off. Switch it on while no spread runs.

- It gives way to every program that does not limit itself, also to a less important one.
- It counts the whole machine, so do not use it in a container with a CPU quota or with CPUs of its own.
- Threads of your program that are not workers of the pool count as others.
- Spreads of different processes that start within the same 100 us do not see each other.


## Event functions

The generic pool calls the functions of `psi::sweater::generic::events` (declared in `impls/generic.hpp`)
when a worker starts, sleeps or takes work, and when a spread starts, invites and ends. They do nothing
until a program defines its own, for a profiler or to set up each thread:

```cpp
void psi::sweater::generic::events::worker_thread_init( hardware_concurrency_t /*worker_index*/ ) noexcept
{
    set_up_this_thread(); // for example mi_thread_init(), or a name for the profiler
}
```

They are weak symbols, which MSVC and clang-cl do not have: `PSI_SWEATER_HAS_WORKER_INIT_HOOK` is 0 there.


## Link-time optimisation

It lets the compiler inline the small functions behind `fire_and_forget()`, if both the library and the
program are built with it (`CMAKE_INTERPROCEDURAL_OPTIMIZATION`). No gain in time was measured: waking a
worker costs far more than these calls.
