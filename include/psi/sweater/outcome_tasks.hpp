////////////////////////////////////////////////////////////////////////////////
///
/// \file outcome_tasks.hpp
/// -----------------------
///
/// (c) Copyright Domagoj Saric 2026.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
///  See http://www.boost.org for most recent version.
///
/// The coroutine tasks of Boost.Outcome (eager<T>, lazy<T>, atomic_eager<T>
/// and atomic_lazy<T> from its coroutine support) on the generic pool.
///
/// A task's body co_awaits the pool's awaitables like any coroutine:
/// shop::schedule(), shop::spread_async() and shop::when_all(). Each of them
/// may resume the task on another thread, and that decides which kind of task
/// may use them:
/// - A lazy task (lazy<T>, atomic_lazy<T>) starts only when it is awaited,
///   after its awaiter has handed it the coroutine to resume at its end, so it
///   may move between threads freely. The coroutine that awaits it resumes on
///   the thread where the task ends.
/// - An eager task (eager<T>, atomic_eager<T>) runs until its first suspension
///   before its creator gets it. Outcome hands an eager task the coroutine that
///   awaits it without synchronising with the task's end, so an eager task
///   that moved to another thread may end while it is being awaited and then
///   never resume its awaiter. An eager task must therefore end on the thread
///   that awaits it, and the pool's awaitables keep it there only on a pool
///   without workers.
///
/// block_on() runs a lazy task on the pool for a thread that is not a
/// coroutine.
///
/// Only available when PSI_SWEATER_WITH_OUTCOME=ON at CMake configure time
/// (see sweater.cmake), with the generic implementation.
////////////////////////////////////////////////////////////////////////////////
#pragma once
//------------------------------------------------------------------------------
#include "impls/generic.hpp"
#include "threading/barrier.hpp"
#include "threading/outcome_future.hpp" // the Outcome namespace

#include <coroutine>
#include <cstddef>
#include <exception>
#include <new>
//------------------------------------------------------------------------------
namespace psi::sweater::generic
{
//------------------------------------------------------------------------------

/// The awaitables of the Outcome that the library was built with
/// (standalone or Boost, see sweater.cmake).
namespace outcome_awaitables = thrd_lite::detail::outcome_ns::awaitables;

namespace detail
{
    // Room for the frame of the coroutine that drives a task for block_on():
    // the frame holds four references and the state of two co_awaits. A frame
    // that does not fit goes on the heap.
    struct block_on_frame
    {
        static constexpr std::size_t capacity{ 256 };
        alignas( __STDCPP_DEFAULT_NEW_ALIGNMENT__ ) std::byte bytes[ capacity ];
    }; // struct block_on_frame

    // Awaits a task and leaves its result in it, for the blocked thread to take.
    template <typename Task>
    struct start_task
    {
        bool           await_ready  ()                                      { return task.await_ready(); }
        decltype(auto) await_suspend( std::coroutine_handle<> const awaiting ) { return task.await_suspend( awaiting ); }
        static void    await_resume () noexcept {}

        Task & task;
    }; // struct start_task

    // The coroutine that drives a task for block_on(): it hops onto the pool,
    // awaits the task there and, at its end, opens the barrier that the
    // blocked thread waits on.
    struct block_on_driver
    {
        struct promise_type
        {
            template <typename Task>
            promise_type( block_on_frame &, shop &, Task &, thrd_lite::barrier & done ) noexcept : p_done{ &done } {}

            // The frame goes into the buffer on the blocked thread's stack when
            // it fits. The size decides, so delete makes the same choice as new.
            template <typename Task>
            static void * operator new( std::size_t const size, block_on_frame & frame, shop &, Task &, thrd_lite::barrier & )
            {
                if ( size <= block_on_frame::capacity )
                {
                    return frame.bytes;
                }
                return ::operator new( size );
            }
            static void operator delete( void * const p_frame, std::size_t const size ) noexcept
            {
                if ( size > block_on_frame::capacity )
                {
                    ::operator delete( p_frame );
                }
            }

            block_on_driver get_return_object() noexcept { return { std::coroutine_handle<promise_type>::from_promise( *this ) }; }

            static std::suspend_never initial_suspend() noexcept { return {}; }

            auto final_suspend() noexcept
            {
                struct open_barrier
                {
                    static bool await_ready() noexcept { return false; }
                    // The last access to the frame: once the barrier opens,
                    // the blocked thread destroys the frame.
                    static void await_suspend( std::coroutine_handle<promise_type> const self ) noexcept { self.promise().p_done->arrive(); }
                    static void await_resume() noexcept {}
                }; // struct open_barrier
                return open_barrier{};
            }

            static void return_void() noexcept {}

            [[ noreturn ]] static void unhandled_exception() noexcept { std::terminate(); }

            thrd_lite::barrier * p_done;
        }; // struct promise_type

        std::coroutine_handle<promise_type> handle;
    }; // struct block_on_driver

    template <typename Task>
    block_on_driver drive( block_on_frame &, shop & pool, Task & task, thrd_lite::barrier & )
    {
        co_await pool.schedule();
        co_await start_task<Task>{ task };
    }
} // namespace detail

/// Runs <VAR>task</VAR>, a lazy Outcome task, on the pool's workers, blocks
/// the calling thread until the task has ended and returns what the task
/// returned. The coroutine that drives the task has its frame on the calling
/// thread's stack, so nothing is allocated besides the task's own frame.
/// \pre The calling thread is not one of the pool's workers: a hop from a
/// worker is queued on that worker's own queue, which the blocked worker would
/// never run.
/// \note An exception that leaves the task's body and that the task's result
/// type cannot hold (outcome<T> holds any, result<T> only those that Outcome
/// turns into an error code) ends the process: Outcome rethrows it out of the
/// task, on the worker that runs it.
template <typename Task>
typename Task::container_type block_on( shop & pool, Task task )
{
    static_assert( Task::promise_type::is_initially_suspended, "block_on() takes a lazy task (lazy<T> or atomic_lazy<T>): an eager task may already run on another thread" );
    detail::block_on_frame frame;
    thrd_lite::barrier     done{ 1 };
    auto const driver{ detail::drive( frame, pool, task, done ) };
    done.wait();
    driver.handle.destroy();
    return task.await_resume();
}

//------------------------------------------------------------------------------
} // namespace psi::sweater::generic
//------------------------------------------------------------------------------
