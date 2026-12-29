# Guide

How to use the pool: which call for what, a sample of each, and the rules for the work. Every sample is
compiled and run by `test/documentation_samples_test.cpp`.

- [Terms](#terms)
- [Which call to use](#which-call-to-use)
- [Loops](#loops)
- [Single items](#single-items)
- [Long tasks](#long-tasks)
- [Coroutines](#coroutines)
- [Interleaved lookups](#interleaved-lookups)
- [Rules for the work](#rules-for-the-work)
- [Waiting and shutting down](#waiting-and-shutting-down)
- [How the implementations differ](#how-the-implementations-differ)


## Terms

| Term              | Meaning                                                                                       |
|-------------------|-----------------------------------------------------------------------------------------------|
| **shop**          | `psi::sweater::shop`, the thread pool object                                                  |
| **worker**        | a thread of the pool                                                                          |
| **caller**        | the thread that makes a call; it can be a worker                                              |
| **spread**        | one parallel loop: a call of `spread_the_sweat()`, or an awaited `spread_async()`             |
| **chunk**         | a range of iterations that one thread runs in one call of the work                            |
| **nested spread** | a spread that starts inside a chunk of another one, its **enclosing** spread                  |
| **item**          | work that is queued by itself; to **fire** is to queue an item and not wait for it            |
| **long task**     | work that may block or run for a long time, on a thread that is not taken from the short work |


## Which call to use

| You have                                                   | Use                                                        | Exceptions of the work               | Allocates (generic pool)              |
|------------------------------------------------------------|------------------------------------------------------------|--------------------------------------|---------------------------------------|
| A loop with many cheap iterations                          | `spread_the_sweat( n, work )`                              | not allowed                          | no                                    |
| A few items of very different cost, or work that throws    | `spread_each( pool, n, work )`                             | the first one, after all have run    | no                                    |
| A short item whose result nobody needs                     | `fire_and_forget( work )`                                  | not allowed                          | not for small work                    |
| A short item with a result                                 | `dispatch( work )`                                         | in the `std::future`                 | yes                                   |
| The same, cheaper                                          | `dispatch_lite( work )`, `dispatch_lite( slot, work )`     | in the future or the slot            | once; not for the result with a slot  |
| Work that blocks or runs for a long time                   | `start_long_task( work )`                                  | not allowed                          | yes, and it starts a thread           |
| A coroutine that must not block its thread                 | `co_await` of `schedule()`, `spread_async()`, `when_all()` | `when_all()` passes the first one on | no                                    |
| Many lookups in data larger than the caches, on one thread | `interleave<G>()`                                          | not allowed                          | not if the coroutine's frame is small |

"Small work" is a function object that fits into a queue entry, for example a lambda that captures a pointer
or two.


## Loops

### `spread_the_sweat`

`spread_the_sweat( iterations, work )` calls `work( begin, end )` for ranges that together cover
`[0, iterations)`, each iteration once, on the calling thread and on workers. It returns when all of them
have run. The sample is in the [README](../README.md#quick-start). The work is not copied: it is used where
it is.

A range is a chunk. Its size is chosen by the pool, and chunks are claimed while the loop runs, so a slow
core, or one that is busy with something else, runs fewer of them. Within a range write a plain loop, which
the compiler can vectorise.

The optional third argument, `parallelizable_iterations_count`, is the smallest number of iterations that is
worth a thread. The generic pool uses at most `iterations / parallelizable_iterations_count` threads, and
with one thread the caller runs everything. The other implementations ignore it here.

### `spread_each`

`spread_each( pool, count, work )` (`spread_each.hpp`) calls `work( i )` once for each index. It hands out
one index at a time, in increasing order, from a counter that all threads share (like `schedule(dynamic,1)`
of OpenMP). It suits a few items whose costs differ a lot. For many cheap iterations `spread_the_sweat()`
costs less.

The work may throw. A throw does not stop the loop: every index still runs, and then the caller gets the
first exception that was caught.

```cpp
try
{
    psi::sweater::spread_each( pool, static_cast<std::uint32_t>( files.size() ), [ & ]( std::uint32_t const i ) { load( files[ i ] ); } );
}
catch ( std::exception const & e ) // the first exception, after every file was tried
{
    report = e.what();
}
```

An optional last argument, the *part scope*, puts the caller's context in place on every thread that takes
part. It is a function that is called with a function `run`. It must not throw, and it must call `run()`
exactly once:

```cpp
// current_request is a thread_local pointer that handle() reads.
psi::sweater::spread_each( pool, count, handle, [ callers = current_request ]( auto const & run ) noexcept
{
    auto const previous{ std::exchange( current_request, callers ) };
    run();
    current_request = previous;
} );
```

Restore what was there before: the calling thread runs a part of the loop too, and a thread that waits for a
nested spread can run a part of another loop in between.

### Loops inside loops

Loops may nest. A nested spread is shared with workers that have nothing to do. If there are none, its
caller runs all of it, so nesting cannot use up the threads and hang.

### Other forms

- `bulk_scheduler{ pool }.bulk( n, f )` (`bulk_scheduler.hpp`) calls `f( i )` for each index and has the
  shape of `std::execution::bulk`. Library code can take it as a template parameter.
- `spread_chunked( pool, work, iterations )` (`spread_chunked.hpp`) makes at most one call of the work for
  each CPU, for work with an expensive start of each call.


## Single items

### `fire_and_forget`

It queues the work and returns at once. The result says whether the pool took it:

```cpp
if ( !pool.fire_and_forget( [ & ]() noexcept { write_log(); } ) )
    write_log(); // the pool did not take it, for example because there is no memory
```

`fire_with_after( work, after )` runs `after` when the work is done: on the same worker, but on the thread
of the loop with libuv.

### `dispatch` and the futures

```cpp
auto answer{ pool.dispatch( [] { return 42; } ) }; // a std::future<int>
```

`dispatch_lite()` returns a `psi::thrd_lite::future`, whose state is a single allocation. With a result slot
of your own nothing is allocated for the result:

```cpp
auto one{ pool.dispatch_lite( [] { return 1; } ) }; // a thrd_lite::future<int>

psi::thrd_lite::result_slot<int> slot; // on the stack: its destructor waits for the result
pool.dispatch_lite( slot, [] { return 2; } );

auto const three{ one.get() + slot.get() };
```

`get()` rethrows an exception of the work. If the pool did not take the work, for example because there is no
memory, it throws a `std::bad_alloc`. With the option `PSI_SWEATER_WITH_OUTCOME` there is also
`dispatch_outcome()`, whose result holds a value, an error code or an exception and does not throw when it
is read.

Do not wait for a future inside a chunk or an item: see [the rules](#rules-for-the-work).


## Long tasks

A long task may run for a long time or block: a loop that serves a connection, a heartbeat, a thread that
waits for jobs. As an item it would take a worker away from the loops, and enough blocking items stop the
whole pool.

`shop::start_long_task( work )` runs the work on a thread that may block, and gives it a `std::stop_token`
if it takes one. It is a static function, because a long task uses nothing of a shop object. The `long_task`
it returns works like a `std::jthread`: its destructor asks the work to stop and waits for its end. Declare
it as the last member, so that the task ends before the members that it uses:

```cpp
class heartbeat
{
public:
    explicit heartbeat( std::chrono::milliseconds const interval )
        : interval_{ interval }, task_{ *psi::sweater::shop::start_long_task( [ this ]( std::stop_token const stop ) noexcept { run( stop ); } ) } {}

private:
    void run( std::stop_token const stop ) noexcept
    {
        // Runs on the thread that asks for the stop. change() notifies under the lock,
        // so the wait below cannot miss it.
        std::stop_callback const wake{ stop, [ this ]() noexcept { stopping_.change( []() noexcept {} ); } };
        for ( ; ; )
        {
            send_heartbeat();
            psi::thrd_lite::monitor::lock_t lock{ stopping_ };
            if ( stopping_.wait_for( lock, interval_, [ & ]() noexcept { return stop.stop_requested(); } ) )
                return;
        }
    }

    std::chrono::milliseconds const interval_;
    psi::thrd_lite::monitor         stopping_;
    psi::sweater::long_task         task_    ; // last: it ends before the members it uses are destroyed
};
```

**When it cannot start.** The result holds the task or the error of the system. The `*` above throws a
`std::system_error` if there is no task. A program that can go on without it asks first, and the work was
then destroyed without having run:

```cpp
if ( auto started{ psi::sweater::shop::start_long_task( work ) }; std::move( started ) )
    task = *std::move( started );
else
    work(); // the system has no thread for it
```

**The handle.** `request_stop()` asks and does not wait. `wait()` waits and does not ask. `finished()` tells
whether the work has ended. `get_stop_token()` gives the token that the work got. Other threads may call
`request_stop()` and `get_stop_token()` while the owner waits, but not while the handle is destroyed or
assigned to. A task that waits for itself ends the process.

**Unloading a module.** When `wait()` has returned, no code of the task runs any more, and the module that
started it may be unloaded. On Windows, `ExitProcess` ends all other threads before the static objects of a
DLL are destroyed, so a `long_task` in such an object returns at once. With the generic pool on Windows, end
the task before `FreeLibrary`, not in `DllMain` or in a static destructor: a thread cannot end while the
loader lock is held.

**How many.** On Windows and Apple systems the long tasks use threads of the system's pool, which has a
limit for the whole process: 500 by the documentation of Windows, 512 by default for Grand Central Dispatch.
When they hold all of them, further tasks and all short work wait. A program that needs hundreds should
select the generic pool, where each task has a thread of its own and a failed start is reported.

**Emscripten.** A long task needs pthreads. The main thread must not wait for a task that it has just
started, unless `PTHREAD_POOL_SIZE` creates the threads up front. This is not tested in CI.


## Coroutines

Any C++20 coroutine can use the pool. `task` stands for the coroutine type of your program:

```cpp
task sum_of_squares( psi::sweater::shop & pool, std::vector<float> & values, float & sum, std::binary_semaphore & done )
{
    co_await pool.schedule(); // from here on a worker runs the coroutine

    auto const size{ static_cast<std::uint32_t>( values.size() ) };
    co_await pool.spread_async( size, [ & ]( std::uint32_t const begin, std::uint32_t const end ) noexcept
    {
        for ( auto i{ begin }; i < end; ++i )
            values[ i ] *= values[ i ];
    } );

    auto const middle{ values.begin() + size / 2 };
    auto const [ first, second ]{ co_await pool.when_all
    (
        [ & ] { return std::accumulate( values.begin(), middle, 0.0f ); },
        [ & ] { return std::accumulate( middle, values.end(), 0.0f ); }
    ) };
    sum = first + second;
    done.release();
}
```

- `schedule()` resumes the coroutine on a worker. If the pool cannot take it (the single-threaded one never
  can), it goes on on the calling thread.
- `spread_async( n, work )` is a loop that does not block. The awaiting thread runs chunks too. If other
  threads are still at work when it has none left, the coroutine is suspended and its thread is free. The
  thread that finishes last resumes it.
- `when_all( f, g, ... )` runs the callables and gives a tuple of their results. One that returns `void` has
  a `std::monostate` there, and if all of them do, there is no tuple. A throw does not stop the others. The
  first exception is rethrown when all have returned.

After each `co_await` the coroutine can be on another thread, so do not hold a mutex across one. The state
is in the coroutine's frame, and the pool allocates nothing for it (libuv allocates a request for each
call).

**With Outcome.** `outcome_tasks.hpp` (option `PSI_SWEATER_WITH_OUTCOME`) brings Outcome's tasks and
`block_on()`, which runs one and blocks the calling thread until it is done:

```cpp
psi::sweater::outcome_awaitables::lazy<outcome::result<int>> answer( psi::sweater::shop & pool )
{
    co_await pool.schedule();
    co_return 42;
}
```

```cpp
auto const result{ psi::sweater::block_on( pool, answer( pool ) ) };
```

`block_on()` takes lazy tasks only (`lazy<T>`, `atomic_lazy<T>`). Do not call it on a worker. The libuv
implementation does not have it.


## Interleaved lookups

`interleave<G>( count, body )` (`interleave.hpp`) does not use the pool. It runs many independent lookups on
the calling thread, up to `G` of them at a time. Each is a coroutine that asks for the memory it needs next
and lets the others run until it arrives:

```cpp
// The largest element that is not above the key, for every key; sorted[ 0 ] is not above any.
psi::sweater::interleave<16>( keys.size(), [ & ]( psi::sweater::interleaver & il, std::size_t const i ) -> psi::sweater::interleave_task
{
    auto first { sorted.data() };
    auto length{ sorted.size() };
    while ( length > 1 )
    {
        auto const half{ length / 2 };
        co_await il.prefetch( &first[ half ] ); // the other lookups run while the line arrives
        first   = ( first[ half ] <= keys[ i ] ) ? first + half : first;
        length -= half;
    }
    found[ i ] = *first;
} );
```

It pays when the data is much larger than the last level cache. For data inside the caches it is slower than
a plain loop: pass `false` as the last argument to run one lookup after another. Measure against the faster
of a search with a branch and one without. The frames are in slots on the stack, 256 bytes each by default
(the second template argument); a larger frame is allocated. The body must not throw and can await only
`il.prefetch()` and `il.yield()`. It can be used inside the chunks of a spread.


## Rules for the work

1. **It does not throw**, except in `dispatch()`, `dispatch_lite()`, `dispatch_outcome()`, `spread_each()`
   and `when_all()`. The other calls refuse work that is not `noexcept` when they are compiled (only the
   single-threaded spread does not check). In the body of `interleave()` a throw ends the process.
2. **It runs on any thread.** Chunks run on the caller and on workers, also when the caller is a worker
   itself. Thread-local values of the caller are not there: see the part scope of
   [`spread_each`](#spread_each).
3. **It must not take a lock that the caller holds**, not even for reading. The caller waits for the chunk,
   and the chunk waits for the caller. Also a second read lock can block: the chunk is on another thread, a
   new reader waits behind a writer that waits, and that writer waits for the caller. The recursive locks do
   not help, because they know their holder by its thread.
4. **It does not wait for other work of the pool**: no `get()` of a future, no `wait_until_idle()`, no
   `block_on()`. If all workers wait, nobody runs what they wait for. A nested spread is allowed, because
   its caller can run all of it.
5. **It does not block for long.** A worker that sleeps in a chunk or an item is missing everywhere else.
   Use a long task.


## Waiting and shutting down

`spread_the_sweat()`, `spread_each()` and `bulk()` wait for their own work. For fired work:

- `psi::sweater::wait_until_idle()` waits until no fired or dispatched work is left. It counts **the whole
  process**, not one shop. It returns `false` after a time limit, which is its argument (5 minutes by
  default). It uses CPU time while it waits. It does not count blocking spreads and long tasks.
- The destructor of a shop waits for its fired work **only on the generic pool**. The other implementations
  use threads that do not belong to the shop. Call `wait_until_idle()` before you destroy what the work
  uses.
- A pool of the system goes on with the work after the shop is gone. Before a module (a DLL) is unloaded,
  wait.
- Coroutines and `submit_raw()` calls are counted on the generic pool and on libuv, not on Windows and Apple
  systems. Wait for them yourself.


## How the implementations differ

The same source runs on all five: each has a `shop` with the same calls. Only the tuning calls belong to the
generic pool alone. `fire_with_after()`, `dispatch()`, `dispatch_lite()` and `dispatch_outcome()` run their work
where `fire_and_forget()` does.

|                                     | generic                                                          | windows                              | apple                          | libuv                                        | single_threaded                           |
|-------------------------------------|------------------------------------------------------------------|--------------------------------------|--------------------------------|----------------------------------------------|-------------------------------------------|
| Default on                          | Linux, Android                                                   | Windows                              | Apple systems                  | nowhere                                      | Emscripten without pthreads               |
| Threads                             | its own: one for each usable CPU, the caller of a spread counted | the process's default thread pool    | Grand Central Dispatch's       | libuv's pool: 4, or `UV_THREADPOOL_SIZE`     | none                                      |
| Chunks of a spread                  | shrink while the loop runs                                       | up to 4 for each CPU                 | up to 4 for each CPU           | up to 4 for each thread                      | one                                       |
| The caller of a spread              | runs chunks                                                      | runs chunks                          | runs chunks                    | runs chunks; all of them if no loop is bound | runs everything                           |
| `parallelizable_iterations_count`   | yes                                                              | only in `spread_async()`             | only in `spread_async()`       | only in `spread_async()`                     | no effect                                 |
| `fire_and_forget()`                 | yes                                                              | yes                                  | yes                            | on the loop's thread                         | on a new thread; at once without pthreads |
| - without memory                    | `false`, or `std::bad_alloc` for work that is not small          | `false`, or it runs in the call      | `false`                        | `false`                                      | throws                                    |
| Coroutine calls                     | yes                                                              | yes                                  | yes                            | yes, while the loop runs                     | on the calling thread                     |
| A long task runs on                 | a thread of its own                                              | a thread of the pool, marked as long | a thread of a queue of its own | a thread of its own                          | a thread of its own; not without pthreads |
| The destructor waits for fired work | yes                                                              | no                                   | no                             | no                                           | no                                        |
| [Tuning calls](tuning.md)           | yes                                                              | no                                   | no                             | no                                           | no                                        |

**The libuv implementation** is for programs that have a libuv loop, such as addons for Node.js. Give it the
loop with `bind_loop()`, on the thread of that loop. The calls marked "on the loop's thread" work only there
(checked by an assertion in debug builds). Before a loop is bound they do not take the work. A spread may start
on any thread, and an awaited one off the loop's thread needs the loop to run. Before the loop is closed, wait
for the work, call `unbind_loop()`, and keep the shop until `uv_run()` has returned.
