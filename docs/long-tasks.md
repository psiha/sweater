# Long tasks

A long task is work that may run for a long time or block: a loop that serves a
connection, sends a heartbeat every few seconds, waits for messages on a socket,
or waits for jobs and runs them one at a time. `shop::start_long_task()` starts
one, and the `long_task` handle it returns asks the work to stop and waits for
it to end (`include/psi/sweater/long_task.hpp`).

## Why not fire_and_forget or dispatch

`fire_and_forget()` and `dispatch()` are made for short work. An item that
blocks there holds a compute worker for as long as it blocks:

- The generic pool has one worker per core. Each blocking item takes a core
  away from every spread and from the items queued after it, and as many
  blocking items as there are workers stop the pool.
- The Windows thread pool adds threads when its callbacks block, but only
  after a delay, during which the queued short work waits.
- GCD also adds threads when items of its global queues block, after a
  delay, but the global queues stop at a limit of their own (64 threads, or
  five per core on machines with more cores, see below), so blocking items
  there also hold back the short work and the spreads.

These calls also give the caller no way to wait for the end of the work other
than `wait_until_idle()`, which waits for all short work in the process, and a
task that runs for the life of the process would keep that from ever returning.

So code that needs blocking work today starts a `std::thread` or
`std::jthread` of its own for it. A long task replaces that thread, with the
same lifetime rules, and leaves the choice of the thread to the shop.

## The interface

```cpp
template <typename F>
static long_task_result shop::start_long_task( F && work );
```

`work` is a `noexcept` function object, invoked once on a thread that may block,
with a `std::stop_token` if it takes one (like the function of a
`std::jthread`). The function object is moved into the task's own allocation.
`long_task_result` is `psi::err::fallible_result<long_task, os_error>`:
the handle, or the platform's own error for why the task could not be started,
passed through unchanged (`os_error` is `psi::err::last_win32_error` on Windows
and `psi::err::last_errno` elsewhere: what `pthread_create`, `CreateThread` or
`CreateThreadpoolWork` reported, `ENOMEM` / `ERROR_NOT_ENOUGH_MEMORY` for an
allocation, `ENOTSUP` where there are no threads). When the task cannot be
started the work is destroyed without running. A result that nobody checked
throws a `std::system_error` with the system's own error code (and its text)
when it is used or destroyed, so a caller that cannot go on without the task needs no `if`:

```cpp
psi::sweater::long_task task{ *shop.start_long_task( work ) }; // throws if it cannot start
```

A caller that can go on without the task asks first, with an rvalue result as
`psi::err` requires: `if ( auto started{ shop.start_long_task( work ) }; std::move( started ) )`.

`start_long_task()` is a static member on every implementation: a task uses
nothing of a shop object, and `psi::sweater::shop::start_long_task( ... )`
compiles wherever the code is built.

`long_task` is movable and not copyable:

| Member | What it does |
|---|---|
| `explicit operator bool` | Whether the handle holds a task: false for a default constructed or moved from handle, and after `wait()`. |
| `request_stop()` | Sets the work's stop token and runs the `std::stop_callback`s registered on it, on the calling thread. Returns whether this call made the request. |
| `get_stop_token()` | The token the work gets. |
| `finished()` | Whether the work has returned and its function object is destroyed. Does not block. |
| `wait()` | Blocks until the work has returned, its function object is destroyed and the thread that ran it has left the task's code, then leaves the handle empty. Does not ask the work to stop. Does nothing on an empty handle. |
| destructor, move assignment | `request_stop()`, then `wait()`, as a `std::jthread` does. |

When `wait()` returns, the work and everything its function object held are
gone, so what the work used may be destroyed, and the module that started the
task may be unloaded (see below).

The stop state (the `std::stop_source`) is the handle's own, not part of the
task's allocation, and it stays in the handle after `wait()`, as a
`std::jthread` keeps its stop source after a join. So other threads may call
`request_stop()` and `get_stop_token()` at the same time as the owner calls
`finished()` or `wait()`. They may not overlap the destructor or an
assignment, which replace the stop state. Everything else is for one thread at
a time.

The work must not wait for its own task: by calling `wait()`, or by destroying
or assigning to its handle (for example when the work holds the last
reference to the object that owns the handle). That would wait for ever, so
the handle terminates the process instead, as a `std::jthread` that joins
itself does (it throws `resource_deadlock_would_occur`, from a destructor). A
debug build reports it through `BOOST_ASSERT` first.

A long task is not counted by `in_flight_count()` and `wait_until_idle()`.

## Replacing a std::jthread

Code that owns a thread usually declares it as its last member, so that the
thread ends before the members it uses are destroyed. The destructor sets a
stop flag and wakes whatever the thread waits on, and the `std::jthread`
member then joins the thread. A `long_task` member takes the same place:

```cpp
class heartbeat
{
public:
    explicit heartbeat( psi::sweater::shop & shop )
        : task_{ *shop.start_long_task( [ this ]( std::stop_token const stop ) noexcept { run( stop ); } ) } // throws if it cannot start
    {}
    // ~heartbeat: the task_ member asks run() to stop, and waits for its end,
    // before the other members are destroyed.

private:
    void run( std::stop_token const stop ) noexcept
    {
        // The stop request wakes the wait below at once, not at its timeout.
        std::stop_callback const wake{ stop, [ this ]() noexcept { waker_.wake(); } };
        while ( !stop.stop_requested() )
        {
            send();
            waker_.wait_for( interval );
        }
    }

    waker              waker_;
    psi::sweater::long_task task_; // last: ended before the rest is destroyed
};
```

The kinds of thread such code has, from a downstream daemon, and how each maps
onto a long task:

| Thread | How it is stopped and waited for | As a long task |
|---|---|---|
| One per client connection, serving its requests | The connection's socket is shut down; the list of connections joins each one when the connection is removed | One task per connection, its handle in the connection's entry |
| A heartbeat to a registry, sleeping between beats | A flag and a socket waker; joined on unregistration and in the destructor | A task whose stop callback wakes the waker |
| A subscription loop that blocks reading a socket | A flag and a waker; joined in the destructor | The same |
| A watchdog that sleeps until the next deadline | A flag under the monitor that it waits on; joined in the destructor | A stop callback that sets the flag and notifies the monitor |
| A job runner that waits for one job at a time | A flag under its monitor; joined in the destructor | The same |
| A thread that waits for an admission and then admits a command | A flag under its monitor | The same |
| A health responder that runs while the process boots | A flag that it polls; the owner joins it by assigning an empty thread | `wait()` after `request_stop()`, or an empty handle assigned |
| A poller that turns a signal into a cancellation while a replay runs | Its `std::stop_token`, polled every few milliseconds | The same token, from the task |

## On each implementation

| Implementation | Where a long task runs | How the handle waits for it |
|---|---|---|
| generic | A thread of its own, started for the task. The pool's workers are for compute; a thread started per task costs tens of microseconds, little for work that runs long. No worker setup runs on it (`events::worker_thread_init` is for the pool's workers). | It joins the thread. |
| windows | A work object of the process's default thread pool, the one the short work uses, whose callback is marked as running long (`SetThreadpoolCallbackRunsLong`), so that the pool does not wait for it before it adds threads for other work. | `WaitForThreadpoolWorkCallbacks`, which returns once the callback has returned to the pool. |
| apple | A serial dispatch queue of the task's own (`dispatch_queue_create`), released as soon as the work is queued. GCD runs a serial queue on an overcommitting thread: one that it adds even when every core is busy, outside the width of the global queues that the short work and the spreads use. | The work is queued in a dispatch group (`dispatch_group_async_f`), and the handle waits for the group, which GCD leaves after the work's function returned. |
| libuv | A thread of its own. The libuv pool has few threads (four by default) and is shared with the event loop's file system and DNS work. | It joins the thread. |
| single_threaded | A thread of its own. Without threads (Emscripten without pthreads) the start fails, because blocking work run in place would never return. | It joins the thread. |

Each implementation gives the task a runner (`detail::long_task_thread`,
`detail::windows_long_task_work`, `detail::gcd_long_task_queue`), which sits in
the task's allocation, starts the task, and waits until the thread that ran it
has left the task's code. A later pool of threads for blocking work in the
generic implementation would be one more runner, without a change in the code
that starts tasks. Like the Windows pool and GCD, it would serve the whole
process, which is why `start_long_task()` is static.

## The thread limit of the platform pools (a known restriction)

Each long task holds a thread for its whole life. On Windows and on Apple the
long tasks run on the platform's own pool, so they share its limit on threads
for the whole process with the short work, the dispatched work and the
spreads:

- Windows: the process's default thread pool has at most 500 threads by its
  documentation. It stopped at 768 on a Windows 11 machine with 16 logical processors (14 of them usable).
- Apple: all of GCD's threads, the overcommitting threads of the long tasks'
  serial queues included, come from the kernel's work queue, whose limit for
  the process is `kern.wq_max_threads` (512 by default). The global queues of
  the short work also have a lower limit of their own
  (`kern.wq_max_constrained_threads`: 64, or five per core on machines with
  more than 12 cores).

Long tasks that hold all of these threads leave none for the short work and
for the next long tasks: those wait in the pool's queue, with no failed start
to tell, and a long task that waits for such work then waits for ever. For the
uses the long tasks are made for (a few dozen of them: connections,
heartbeats, watchdogs, job runners) the limits are far away, so the long tasks
use the platform's pool instead of threads of their own, and the pool reuses
its threads from one task to the next. A process that needs hundreds of long tasks
should use the generic implementation, which starts a thread per task and
reports a failed start (the system's `EAGAIN` or Win32 error) when the system has no more threads.

This is to be revisited if a real use comes close to the limits. On Windows
the long tasks can then get a pool of their own (`CreateThreadpool`, with a
higher `SetThreadpoolThreadMaximum`), and on Apple threads of their own.

This table shows the effect of marking the callbacks as running long on
Windows. It was measured on a Windows 11 machine with 16 logical processors
(14 of them usable): 256 blocking
callbacks submitted to the default pool at once, then one short callback.

| How the 256 callbacks block | Marked as running long | Not marked |
|---|---|---|
| each on an event of its own | all running after 23 ms; the short callback ran 15 ms later | the same |
| all on one shared event, or one shared address (`WaitOnAddress`) | all running after 24 to 26 ms; the short callback ran 15 ms later | 67 running after 10 s, 196 after 30 s; the short callback had not run after 10 s |

The times in this table (23 to 26 ms, 15 ms) were not taken in an idle window of the
machine, so read them as an order of magnitude. The counts (all running, 67
after 10 s, 196 after 30 s) are the point of the table.
TODO: measure the table again on an idle machine, 10 rounds, and say how many of
its logical processors were usable.

So without the mark the pool adds threads at once only for callbacks that
block on objects of their own, and only a few per second for callbacks that
share what they wait on, while the short work waits behind them. Long tasks
often share it (job runners that wait on one queue, for example), which is why
the windows shop marks them. With 1000 blocking callbacks, marked, the pool
stopped at 768 running ones, and the short callback did not run within 10 s.

## Unloading a module, and the exit of a process

`wait()` returns only once the thread that ran the task has left the task's
code: the work, the destruction of its function object, and the return
through the code that called it, all of which is compiled into the module (the
executable, DLL or shared library) that started the task. So the module may be
unloaded as soon as `wait()` has returned. Waiting only for a flag that the
task sets at its end would not do: the task's thread still returns through
the module's code after it set the flag, and an unload at that moment crashes
the process.

Two platform rules remain:

- On Windows, `ExitProcess` ends every other thread first and only then runs
  the static destructors of the DLLs. A `long_task` held in a static of a DLL
  (a Node.js addon, for example) then has no thread left to wait for: the
  handle sees that the process is exiting (`RtlDllShutdownInProgress`), returns
  at once, and leaves the task's allocation to the exit. On Linux and macOS,
  `exit()` runs the static destructors while the other threads still run, so
  the handle stops the task and waits for it as usual.
- On Windows with the generic implementation, a task must not be ended from
  `DllMain`, or from a DLL's static destructor while `FreeLibrary` unloads the
  DLL: joining the task's thread waits for the thread's exit, which needs the
  loader lock that `FreeLibrary` holds. This is the same rule as for a
  `std::thread`. End the task before the DLL is unloaded. The thread pool of
  the windows implementation does not need the loader lock to report the end
  of a callback.

## Emscripten

Only the single_threaded shop runs there. Without pthreads, a task cannot
start. With pthreads, a new thread only starts once the browser's main thread
yields to its event loop, unless the build creates its workers up front
(`PTHREAD_POOL_SIZE`): the main thread must not wait for a task that it has
just started, or it waits for ever. No CI build covers Emscripten.

## What a task allocates

One allocation holds the task's state (the completion flag, the id of the
thread that runs the work, and the token that the work gets), the runner, and
the work's function object. The `std::stop_source` that the handle holds
allocates the shared stop state. The handle frees the task's allocation in
`wait()`, once the thread that ran the task has left it, so once the handle
has waited nothing of the task stays behind; only a `std::stop_token` that
someone still holds keeps the shared stop state.

## Tests

`test/long_task_test.cpp` runs on every implementation the CI builds: the
platform's own one and the generic pool on Linux, macOS and Windows. Built
again as `sweater_long_task_single_threaded_test` and
`sweater_long_task_libuv_test` (where libuv is found, which the Linux builds of
the CI install), it runs against those two shops. It checks that:

- the work runs on another thread and the wait returns after it, with the
  start called as a static member;
- a stop request reaches the work, also through a stop callback that wakes
  blocked work, and also when another thread makes it while the owner waits,
  after which the stop token still shows the request;
- the destructor and the move assignment stop the task and wait for it;
- the wait returns only after the work's function object is destroyed, and,
  where a task has a thread of its own, only after the thread has exited
  (after the destructors of its `thread_local` objects);
- blocking tasks run beside short work, dispatched work and a spread: twice as
  many as the shop has workers, and hundreds of them: 1000 where each task
  has a thread of its own, 256 on the Windows pool and on GCD, well below
  their limits (see above);
- 256 tasks that all block on one shared object start within 10 s, which on
  Windows needs the callbacks marked as running long (without the mark, about
  70 of them had started after 10 s);
- a long task does not count as work in flight;
- a failed start destroys the work without running it;
- the task's allocation is freed by the wait (counted through replaced
  aligned `operator new` and `delete`), also when hundreds of short tasks end
  while their handles wait or go away;
- work that ends its own task terminates the process (a death test);
- an empty, moved from or already waited for handle can be waited for;
- a module that starts a task can be unloaded right after the task ended, 200
  times over, and is really unloaded (`long_task_module.cpp`);
- a process exits while a task still runs in a static of a module (on Windows,
  after `ExitProcess` has ended the task's thread).

No test can tell these apart:

- On Apple, a serial queue per task against the global queue: GCD also adds
  threads for work blocked in the kernel on the global queue, so a test with
  blocking tasks passes either way.
- The process exit check in the Windows runners: in a measurement,
  `WaitForThreadpoolWorkCallbacks` also returned during the exit without it.
  The check stays, because the pool does not document that behaviour.
