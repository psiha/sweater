# sweater and similar libraries

What to choose by. There are no timings here, because none were taken under equal conditions. The
[versions and sources](#versions-and-sources) are at the end; "none found" means that a search of the
sources of that version found nothing, and "not checked" that nobody looked. *Caller* is the thread that
starts the loop.

Three of the systems below (Grand Central Dispatch, the Windows thread pool, libuv) are also implementations
that sweater can run on.

## Loops

| Library                      | How a loop is divided                                             | Does the caller work?                   | A loop inside a loop                | Idle workers                                                  |
|------------------------------|-------------------------------------------------------------------|-----------------------------------------|-------------------------------------|---------------------------------------------------------------|
| **sweater**, own pool        | ranges claimed while it runs, large first; or one index at a time | yes                                     | shared with idle workers            | spin, then sleep                                              |
| oneTBB                       | split in halves, idle workers steal; other partitioners           | yes                                     | yes; arenas and isolation           | spin and yield, then sleep                                    |
| OpenMP (GCC, LLVM)           | static, dynamic or guided, chosen by the program                  | yes                                     | serial unless enabled               | spin, then sleep (LLVM: after 200 ms, at once on hybrid CPUs) |
| Taskflow                     | guided by default; static, dynamic, random                        | on a worker with `corun()`; others wait | yes                                 | steal, yield, then sleep                                      |
| Rayon (Rust)                 | split in halves, idle workers steal                               | on a worker; others wait                | yes                                 | yield for a few rounds, then sleep                            |
| BS::thread_pool              | equal blocks, one for each thread by default                      | no                                      | can deadlock (an option detects it) | sleep                                                         |
| enkiTS                       | ranges that are split and stolen, minimum size set by the program | yes, a waiting thread runs tasks        | yes                                 | spin with a growing pause, then sleep                         |
| stdexec `static_thread_pool` | one equal range for each thread                                   | no                                      | as a chain of senders               | steal, then sleep                                             |
| Grand Central Dispatch       | one index at a time from a counter                                | yes                                     | yes, with fewer threads for each    | managed by the system                                         |
| folly, Windows pool, libuv   | no parallel loop                                                  |                                         |                                     | sleep; folly's and Windows' threads end after a while         |

## Use

| Library                | Blocking work                                                    | Coroutines     | Cancel                          | Exceptions of the work                                   | CPUs it counts                                           | Platforms, form, licence                                                               |
|------------------------|------------------------------------------------------------------|----------------|---------------------------------|----------------------------------------------------------|----------------------------------------------------------|----------------------------------------------------------------------------------------|
| **sweater**            | a long task on a thread of its own                               | yes            | long tasks only                 | futures and `spread_each()`; not in `spread_the_sweat()` | affinity and container quota (rounded to nearest)        | Windows, Linux, macOS, Android; static library, C++20; MIT                             |
| oneTBB                 | a task can be suspended and resumed                              | none found     | a group of tasks                | the first one cancels the rest and is rethrown           | affinity and quota (rounded up)                          | Windows, Linux, macOS, Android; library; Apache-2.0                                    |
| OpenMP                 | none                                                             | none           | `cancel`, off by default        | must not leave the parallel region                       | affinity; no quota found                                 | part of the compiler; GPL with runtime exception (GCC), Apache-2.0 with LLVM exception |
| Taskflow               | none found                                                       | none found     | a run of a graph                | the first one cancels the rest and is rethrown           | the count of the standard library                        | Windows, Linux, macOS; header only, C++20; MIT                                         |
| Rayon                  | its documentation warns against it                               | none found     | none found                      | a panic reaches the caller                               | quota; affinity not checked                              | the targets of Rust; MIT or Apache-2.0                                                 |
| BS::thread_pool        | none                                                             | none found     | items that are still queued     | futures                                                  | the count of the standard library; affinity as an option | Windows, Linux, macOS; one header, C++17; MIT                                          |
| enkiTS                 | tasks for one chosen thread                                      | none found     | none found                      | none found                                               | the count of the standard library                        | Windows, Linux, macOS, Android; two source files, C++11 with a C interface; zlib       |
| folly                  | none found                                                       | yes            | cancellation tokens             | futures and coroutines                                   | affinity; no quota found                                 | large library with Boost and glog; Apache-2.0                                          |
| stdexec                | none found                                                       | yes            | stop tokens                     | the error channel of senders                             | the count of the standard library; knows NUMA            | header only, C++20, experimental; Apache-2.0 with LLVM exception                       |
| Grand Central Dispatch | adds threads, up to a limit                                      | none (C)       | blocks that have not started    | end the process                                          | the system decides                                       | Apple systems; other ports not checked; Apache-2.0                                     |
| Windows thread pool    | adds threads, up to 500 by default; long callbacks can be marked | with C++/WinRT | callbacks that have not started | not checked                                              | the system decides                                       | part of Windows                                                                        |
| libuv                  | made for it: 4 threads by default, up to 1024                    | none (C)       | requests that have not started  | none (C)                                                 | none: a fixed number of threads                          | many systems; library; MIT                                                             |

## Where sweater differs

- **The caller finishes the loop alone if nobody comes.** So loops can be nested without limit, and a busy
  pool delays a loop but cannot block it.
- **A blocking loop on its own pool allocates nothing.** Its state is on the caller's stack. libdispatch
  claims its iterations in a similar way.
- **The same source runs on the pool of the system.** The price is that some calls
  [behave differently](guide.md#how-the-implementations-differ) or are missing there.
- **It counts a container's CPU quota**, like oneTBB and Rayon.

**Several processes on one machine.** Pools with one thread for each CPU get in each other's way when they
work at the same time. sweater has [two optional limits](tuning.md#processes-that-share-the-cpus). Others:
GCC's OpenMP can start fewer threads by the load of the machine (`OMP_DYNAMIC`, off by default). oneTBB's
Python module can share a limit between processes (`--ipc`); whether its new coordination layer (TCM) works
between processes was not checked. Elsewhere none was found, or it is left to the system.

## What sweater lacks

- **Algorithms.** No reduction, scan, sort, pipeline or task graph. oneTBB and Taskflow have them, and
  OpenMP has reductions.
- **Cancelling.** A loop that runs and an item that is queued cannot be stopped.
- **Exceptions in `spread_the_sweat()`.** `spread_each()` passes one on, but only after every index has run.
- **Priorities of items.** Only the threads of the generic pool have one. BS::thread_pool, enkiTS, folly and
  the arenas of oneTBB have them.
- **Placement.** Nothing knows about NUMA nodes or kinds of core. oneTBB can bind an arena to them.
- **An idle pool that uses no CPU time.** Workers of the generic pool spin for a moment when they run out of
  work, which costs CPU time when work comes seldom.
- **Packaging.** No releases or version tags, not header only, and several other repositories are needed.
  Packages in vcpkg or Conan: not checked.
- **Large loops.** The number of iterations has 32 bits.

## Versions and sources

Read on 2026-12-28 and 29.

| Project             | Version                      | Source                                                                                              |
|---------------------|------------------------------|-----------------------------------------------------------------------------------------------------|
| oneTBB              | v2023.3.0                    | https://github.com/uxlfoundation/oneTBB (`src/tbb`, `include/oneapi/tbb`, `doc/main/tbb_userguide`) |
| libgomp             | GCC 16.1.0                   | https://github.com/gcc-mirror/gcc (`libgomp`)                                                       |
| libomp              | llvmorg-23.1.8               | https://github.com/llvm/llvm-project (`openmp/runtime/src`)                                         |
| Taskflow            | v4.1.0                       | https://github.com/taskflow/taskflow                                                                |
| Rayon               | v1.12.0                      | https://github.com/rayon-rs/rayon (`rayon-core/src`)                                                |
| BS::thread_pool     | v5.1.0                       | https://github.com/bshoshany/thread-pool                                                            |
| enkiTS              | v1.12                        | https://github.com/dougbinks/enkiTS                                                                 |
| folly               | v2026.12.28.00               | https://github.com/facebook/folly (`folly/executors`, `folly/coro`, `folly/system`)                 |
| stdexec             | commit 4308410 of 2026-12-28 | https://github.com/NVIDIA/stdexec                                                                   |
| libdispatch         | 1542.100.32                  | https://github.com/apple-oss-distributions/libdispatch (`src/apply.c`, `src/init.c`)                |
| Windows thread pool | page of 2026-07-17           | https://learn.microsoft.com/en-us/windows/win32/procthread/thread-pools                             |
| libuv               | v1.53.0                      | https://github.com/libuv/libuv (`src/threadpool.c`, `docs/src/threadpool.rst`)                      |
