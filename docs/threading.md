# Locks, wait objects and shared memory

The headers in `psi/sweater/threading/` do not need a pool. Everything is in `psi::thrd_lite`. Taking a
lock, waiting and waking never throw, with one exception: a read lock of `basic_rrw_mutex` throws
`std::bad_alloc` when there is no memory for its list.

- [Which one](#which-one)
- [Reader-writer locks](#reader-writer-locks)
- [Monitor](#monitor)
- [Barrier](#barrier)
- [Memory shared between processes](#memory-shared-between-processes)
- [A lock whose owner may die](#a-lock-whose-owner-may-die)
- [When a process dies](#when-a-process-dies)


## Which one

| You need                                          | Use                                                                        | Header                          |
|---------------------------------------------------|----------------------------------------------------------------------------|---------------------------------|
| One thread at a time                              | `mutex`                                                                    | `mutex.hpp`                     |
| Many readers or one writer                        | `rw_mutex`; for recursive reads see below                                  | `rw_mutex.hpp`, `rrw_mutex.hpp` |
| The same, where a writer must get in              | `futex_rw_mutex`; `rw_mutex` does not promise it everywhere                | `futex_rw_mutex.hpp`            |
| To wait until a condition holds                   | `monitor`: a mutex and a condition variable in one object                  | `monitor.hpp`                   |
| To wait until N threads have arrived, once        | `barrier`                                                                  | `barrier.hpp`                   |
| To count events that threads wait for             | `semaphore`: `signal( count )`, `wait()`, `try_wait()`                     | `semaphore.hpp`                 |
| A lock held for a few instructions                | `spin_lock`; a waiter uses its CPU the whole time                          | `cpp/spin_lock.hpp`             |
| A lock in memory that processes share             | `basic_futex_rw_mutex<sharing::process_shared>`                            | `futex_rw_mutex.hpp`            |
| The same, when an owner may die while it holds it | `robust_mutex`                                                             | `robust_mutex.hpp`              |
| A result from another thread                      | `promise`, `future`, `result_slot`                                         | `future.hpp`                    |
| A thread                                          | `thread`: like `std::thread`; assign the function to start it, and join it | `thread.hpp`                    |

`with_lock( lock, fn, args... )` (`with_lock.hpp`) calls `fn( args... )` under a lock and returns its
result. It takes every type that `std::scoped_lock` takes.


## Reader-writer locks

A thread that holds a read lock may take it again only where the last column says so. Otherwise it waits for
ever as soon as a writer has started to wait in between.

| Lock                                           | Who gets in first when a writer waits and another reader comes                                  | Second read lock of the same thread                |
|------------------------------------------------|-------------------------------------------------------------------------------------------------|----------------------------------------------------|
| `rw_mutex`                                     | glibc, macOS: the writer. Windows: no order. Android, musl: the reader                          | **can deadlock** (an assertion in debug builds)    |
| `futex_rw_mutex`                               | the writer                                                                                      | **can deadlock**                                   |
| `basic_rrw_mutex`                              | glibc, macOS: the writer. Windows: no order. Android, musl: the reader                          | allowed: the lock remembers what each thread holds |
| `reader_preferring_futex_rw_mutex`             | the reader: a writer waits for ever if there is always a reader inside                          | allowed                                            |
| `reader_preferring_rw_mutex`, also `rrw_mutex` | Linux with glibc: the reader, and a writer can wait for ever. Elsewhere it is `basic_rrw_mutex` | allowed                                            |

- `rw_mutex` is the lock of the system: `pthread_rwlock_t`, or `SRWLOCK` on Windows. With glibc it is set to
  prefer writers, and the manual of macOS says that writers are favored. On Windows it gives a writer no
  guarantee: while reads overlap, a writer can be kept out for as long as they do, as seen on Windows on
  Arm. Where a writer must get in, take `futex_rw_mutex`. The sources of the C libraries of Android and
  musl prefer readers here, so a writer can wait for ever; this was read, not tested. `futex_rw_mutex`
  prefers the writer everywhere.
- The futex locks are a single word, against 56 bytes for `pthread_rwlock_t` with glibc and 200 on macOS.
  Without contention they cost less than `rw_mutex`, and `basic_rrw_mutex`, which keeps a list for each
  thread, costs more.
- **macOS:** the futex locks use private system calls (`__ulock_wait()`, `__ulock_wake()`), which a future
  version of the system can change or remove.
- No writer lock is recursive, and a read lock cannot be turned into a write lock.
- "The same thread" means exactly that. A chunk of a spread runs on another thread and is a new reader, see
  [the rules for the work](guide.md#rules-for-the-work).

The guards of `rw_mutex` are `ro_lock` for reading and `rw_lock` for writing. `rw_lock` is for `rrw_mutex`
too, whose read guard is `rro_lock`. `basic_ro_lock<Lock>` is the read guard of any of the three locks that
are not futex locks.

```cpp
class table
{
public:
    int  read (                 ) const { psi::thrd_lite::ro_lock const lock{ mutex_ }; return value_; }
    void write( int const value )       { psi::thrd_lite::rw_lock const lock{ mutex_ }; value_ = value; }

private:
    mutable psi::thrd_lite::rw_mutex mutex_;
    int                              value_{ 0 };
};
```

All of them work with `std::shared_lock` and `std::unique_lock`, which are the guards for the futex locks.


## Monitor

A waiter names its condition, and `change()` changes the state under the lock and wakes the waiters:

```cpp
psi::thrd_lite::monitor jobs_changed;
std::deque<job>         jobs;
```

```cpp
jobs_changed.change( [ & ] { jobs.push_back( { 7 } ); } ); // changes under the lock and wakes the waiters
```

```cpp
psi::thrd_lite::monitor::lock_t lock{ jobs_changed };
jobs_changed.wait( lock, [ & ] { return !jobs.empty(); } );
auto const next{ jobs.front() };
jobs.pop_front();
lock.unlock();
```

`wait_for()` and `wait_until()` have a time limit, measured with the steady clock, and return whether the
condition holds. `notify_one()` and `notify_all()` are there for a state that was changed in another way
under the lock.


## Barrier

`barrier` counts down once, unlike `std::barrier`, which starts again. The threads that arrive do not wait,
and one thread waits for all of them:

```cpp
psi::thrd_lite::barrier all_ready{ 3 };
for ( auto & thread : threads )
    thread = [ & ]() noexcept { ++ready; all_ready.arrive(); };
all_ready.wait(); // one thread waits, once
```

`add_expected_arrival()` adds one more, as long as not all have arrived. When `wait()` has returned, the
barrier may be destroyed.


## Memory shared between processes

Primitives with the policy `sharing::process_shared` live in memory that several processes map, each at its
own address. They hold no pointer and no handle.

```cpp
struct shared_counter
{
    psi::thrd_lite::basic_futex_rw_mutex<psi::thrd_lite::sharing::process_shared> mutex;
    std::uint64_t                                                                 value{ 0 };
};
```

```cpp
// One process creates the object, before the others use it.
auto & counter{ *std::construct_at( static_cast<shared_counter *>( memory ) ) };
```

One process also destroys it, when all have stopped using it. The primitives:

- `basic_futex`: wait until a word changes, also with a time limit (`wait_if_equal_for()`),
- `basic_futex_rw_mutex` and `basic_reader_preferring_futex_rw_mutex`,
- `basic_futex_semaphore` and `basic_futex_barrier`,
- `spin_lock` as it is, on every system but Emscripten,
- `robust_mutex` as it is, see below.

Nothing else can be shared: not `mutex`, `rw_mutex`, `rrw_mutex`, `monitor`, `condition_variable`, `future`
or `thread`. Use `basic_futex_rw_mutex` as the mutex, and a `basic_futex` as the condition.

| System                       | The futex primitives                                                                                                                                              |
|------------------------------|-------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| Linux, Android               | yes                                                                                                                                                               |
| macOS                        | yes, with the private system calls named above                                                                                                                    |
| iOS, tvOS, watchOS, visionOS | from the deployment targets iOS and tvOS 17.4, watchOS 10.4 and visionOS 1.1                                                                                      |
| Windows                      | yes, emulated with named semaphores: every wake wakes all waiters. Do not destroy a shared `futex_rw_mutex` while another process may still be in a release of it |
| Emscripten                   | no: processes never share memory                                                                                                                                  |

`PSI_THRD_LITE_HAS_SHARED_FUTEX` tells at compile time whether they exist.

- **Time limits** are measured with a monotonic clock (`robust_mutex`: with the real-time clock where the C
  library has no `pthread_mutex_clocklock()`).
- **A wait may return without a reason.** The callers of `basic_futex` test their condition again after each
  return.
- **The layout** depends only on the system, the architecture and the version of the library. Debug and
  Release builds, and builds with a different `PSI_SWEATER_USE_CALLER_THREAD`, can share objects. A 32 bit
  and a 64 bit process can share all of them except a Linux `robust_mutex`.
- **Windows sessions.** The kernel objects are visible in one logon session. To share them with others,
  define `PSI_THRD_LITE_KERNEL_OBJECT_NAMESPACE` as `L"Global\\"`; the process that creates them then needs
  the privilege `SeCreateGlobalPrivilege`. The processes have to run as the same user.


## A lock whose owner may die

`robust_mutex` exists on Linux (not Android), FreeBSD and Windows (`PSI_THRD_LITE_HAS_ROBUST_MUTEX`). Its
`lock()` tells what happened to the owner before, so it has no guard:

```cpp
bool add_one( psi::thrd_lite::robust_mutex & mutex, std::uint64_t & value )
{
    using enum psi::thrd_lite::lock_status;
    auto const status{ mutex.lock() };
    if ( ( status != acquired ) && ( status != owner_died ) )
        return false; // nobody can use the lock any more
    if ( status == owner_died )
    {
        value = 0; // repair what the dead process may have left half done
        mutex.make_consistent();
    }
    ++value;
    mutex.unlock();
    return true;
}
```

Unlocking after `owner_died` without `make_consistent()` makes the lock `not_recoverable` for everybody.
`try_lock()` and `try_lock_for()` also return `busy`. It is not recursive. On Windows each lock takes a few
system calls, so do not use it on hot paths.


## When a process dies

| It dies                                                          | Then                                                                                                                                   |
|------------------------------------------------------------------|----------------------------------------------------------------------------------------------------------------------------------------|
| while it waits on a futex                                        | nobody else is blocked. On Windows it stays registered until the next wake, which is harmless                                          |
| while it holds a `futex_rw_mutex` (either side) or a `spin_lock` | the lock stays held for ever: nothing in it says who holds it                                                                          |
| while it waits on a `semaphore`                                  | the semaphore is one signal short from then on                                                                                         |
| before it arrives at a `futex_barrier`                           | the waiter waits for ever                                                                                                              |
| while it holds a `robust_mutex`                                  | the next `lock()` returns `owner_died`                                                                                                 |
| after it changed a futex word and before its wake was complete   | they may sleep on. A waiter that must survive this uses `wait_if_equal_for()` and looks at the shared state again after the time limit |
