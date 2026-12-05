////////////////////////////////////////////////////////////////////////////////
///
/// \file long_task.hpp
/// -------------------
///
/// A long task: work that may run for a long time or block (in a poll, a
/// sleep, a wait on a socket or a lock), started by a shop next to its compute
/// work, so that it never holds a compute worker for the time it blocks.
///
/// fire_and_forget() and dispatch() are made for short work. A blocking item
/// there takes one of the workers for as long as it blocks: the generic pool
/// has one worker per core, so each blocking item takes a core away from every
/// spread and every later item, and as many blocking items as workers stop the
/// pool. The Windows pool and GCD add threads when work blocks, but only
/// after a delay, and GCD's global queues stop at a limit of their own (64
/// threads, or five per core on machines with more cores). A long task tells
/// the shop that its work blocks, and the shop gives it a thread that does
/// not count against the compute workers:
/// - generic, libuv and single_threaded: a thread of its own, started for the
///   task and joined by its handle;
/// - windows: a work object of the process's default thread pool, whose
///   callback is marked as running long, so that the pool does not wait for
///   it before it adds threads for other work. The tasks share the pool's
///   limit on threads (500 by the documentation) with the short work;
/// - apple: a serial dispatch queue of its own, which GCD runs on an
///   overcommitting thread: one that GCD adds even when every core is busy,
///   outside the width of the global queues that the compute work uses. The
///   tasks share the limit of the kernel's work queue (512 threads by
///   default) with all other GCD work.
///
/// The caller holds the task through a long_task handle, which works like a
/// std::jthread: it asks the work to stop (a std::stop_token that the work
/// takes as its argument, if it takes one), waits for the work to end, and its
/// destructor does both. When wait() returns, the work has returned, its
/// function object has been destroyed, and the thread that ran it has left
/// the task's code: the implementation waits for that the way the platform
/// reports it (the thread's exit, the end of the pool callback, the dispatch
/// group). So what the work used may be destroyed then, and even the module
/// (DLL or shared library) that started the task may be unloaded. The handle
/// frees what the task allocated for itself (one allocation for the function
/// object, the thread or pool object that runs it and the completion state,
/// plus the shared state of the task's std::stop_source), so nothing stays
/// behind.
///
/// start_long_task() returns a long_task_result (psi::err's fallible_result):
/// the handle, or the platform's own error for why the task could not be
/// started (os_error: what pthread_create or the allocator reported, errno, or
/// the last Win32 error). A result that is not checked throws that error as
/// soon as it is used or destroyed, so a caller that has no use for the
/// handle's absence just writes
///     long_task task{ *shop::start_long_task( work ) };
/// and gets an exception when the start fails; one that can go on without the
/// task asks the result first.
///
/// A long task is not counted by in_flight_count() or wait_until_idle(),
/// which are for the short work of fire_and_forget(): a task that runs for the
/// whole life of a process would keep them from ever reporting idle.
///
/// (c) Copyright Domagoj Saric 2026.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
///  See http://www.boost.org for most recent version.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
#include "detail/config.hpp"

#include <psi/err/fallible_result.hpp>
#ifdef _WIN32
#   include <psi/err/win32.hpp>
#   include <boost/winapi/error_codes.hpp>
#else
#   include <psi/err/errno.hpp>
#endif

#include <boost/assert.hpp>
#include <boost/core/no_exceptions_support.hpp>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
#include <stop_token>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

class long_task;

/// The error of a start that failed: the platform's own, unchanged. On
/// Windows the last Win32 error, on the others errno (the value that
/// pthread_create or the allocator reported). psi::err throws it, as the text
/// the system gives for it, when nobody checked the result.
#ifdef _WIN32
using os_error = err::last_win32_error;
#else
using os_error = err::last_errno;
#endif

namespace detail
{
    // What a running long task shares with its handle. It is the base of the
    // task's one allocation (long_task_block below), which also holds the
    // work's function object and the runner: what the implementation uses to
    // run the task on a thread that may block and to wait until that thread
    // has left the task's code.
    class long_task_state
    {
    public:
        long_task_state( long_task_state const & ) = delete;
        long_task_state & operator=( long_task_state const & ) = delete;

        // Called by the thread that runs the task: runs the work, destroys its
        // function object, then marks the task as ended.
        void run() noexcept
        {
            runner_thread_.store( std::this_thread::get_id(), std::memory_order_relaxed );
            run_work_( *this );
            ended_.store( true, std::memory_order_release );
        }

        // Whether the work has returned and its function object is destroyed.
        [[ nodiscard ]] bool ended() const noexcept { return ended_.load( std::memory_order_acquire ); }

        // Whether the calling thread is running the task's work, and would
        // wait for itself. (A pool thread that ran the task and ended it may
        // run other work later, which may wait for the task.)
        [[ nodiscard ]] bool would_wait_for_itself() const noexcept
        {
            return !ended() && ( runner_thread_.load( std::memory_order_relaxed ) == std::this_thread::get_id() );
        }

        // Called by the handle: blocks until the thread that ran the task has
        // left the task's code, then frees the allocation.
        void join_and_free() noexcept { join_and_free_( *this ); }

        std::stop_token const work_token; // what the work is given

    protected:
        using entry = void ( long_task_state & ) noexcept;

        long_task_state( std::stop_token token, entry & run_work, entry & join_and_free ) noexcept
            : work_token{ std::move( token ) }, run_work_{ run_work }, join_and_free_{ join_and_free } {}
        ~long_task_state() = default;

    private:
        std::atomic<bool>            ended_        { false };
        std::atomic<std::thread::id> runner_thread_{};
        entry & run_work_;
        entry & join_and_free_;
    }; // class long_task_state

    // The one allocation of a task. Runner is the implementation's part, with
    //  os_error start( long_task_state & ) noexcept: arranges for state.run()
    //      to be called on a thread that may block; the platform's error
    //      (value != os_error::no_error) when it cannot;
    //  bool join() noexcept: called once, after a successful start; blocks
    //      until that thread has left the task's code (returned from the pool
    //      callback, or exited), and returns false only when the process is
    //      exiting and that thread was ended with it before it could;
    //  and a destructor that releases what start() acquired.
    // The work's function object is constructed after the block and destroyed
    // by the task (or by a start that failed), so it sits in a union.
    template <typename Runner, typename Work>
    class long_task_block final : public long_task_state
    {
    public:
        explicit long_task_block( std::stop_token token ) noexcept
            : long_task_state{ std::move( token ), run_work, join_and_free_block } {}
        ~long_task_block() noexcept {}

        Runner runner;
        union { Work work; };

    private:
        static void run_work( long_task_state & state ) noexcept
        {
            auto & work{ static_cast<long_task_block &>( state ).work };
            if constexpr ( std::is_invocable_v<Work &, std::stop_token> )
                work( state.work_token );
            else
                work();
            std::destroy_at( &work );
        }

        static void join_and_free_block( long_task_state & state ) noexcept
        {
            auto * const p_block{ &static_cast<long_task_block &>( state ) };
            if ( PSI_LIKELY( p_block->runner.join() && p_block->ended() ) )
                delete p_block;
            // Otherwise the process is exiting and has already ended the
            // task's thread (on Windows, ExitProcess ends every other thread
            // before the static destructors of DLLs run). The allocation, and
            // whatever the work's function object holds, is left to the exit.
        }
    }; // class long_task_block

    template <typename Work>
    constexpr bool is_long_task_work
    {
        std::is_invocable_v<Work &, std::stop_token> ? std::is_nothrow_invocable_v<Work &, std::stop_token> : std::is_nothrow_invocable_v<Work &>
    };

    template <typename F>
    constexpr bool nothrow_long_task_construction{ std::is_nothrow_constructible_v<std::decay_t<F>, F &&> };

    // Makes the handle of a started task.
    struct long_task_access
    {
        static long_task make( long_task_state & state, std::stop_source && stop_source ) noexcept;
    };

} // namespace detail

/// The handle of a long task (see the top of this file). Movable, not
/// copyable. Like a std::jthread, one thread at a time uses a handle (its
/// owner). Other threads may call request_stop() and get_stop_token() at the
/// same time as the owner calls finished() or wait(): the stop state lives in
/// the handle itself and stays there after the wait, as a std::jthread keeps
/// its std::stop_source after a join. They may not overlap the destructor or
/// an assignment, which replace the stop state.
class [[ nodiscard ]] long_task
{
public:
    /// An empty handle: no task.
    long_task() noexcept = default;

    long_task( long_task && other ) noexcept
        : p_state_{ std::exchange( other.p_state_, nullptr ) }, stop_source_{ std::move( other.stop_source_ ) } {}
    long_task( long_task const & ) = delete;

    /// Ends the task this handle holds (as the destructor does) before it takes
    /// over the other's.
    long_task & operator=( long_task && other ) noexcept
    {
        if ( this != &other )
        {
            stop_and_wait();
            p_state_     = std::exchange( other.p_state_, nullptr );
            stop_source_ = std::move( other.stop_source_ );
        }
        return *this;
    }
    long_task & operator=( long_task const & ) = delete;

    /// Asks the work to stop and waits for it to end, as std::jthread does.
    ~long_task() noexcept { stop_and_wait(); }

    /// Whether the handle holds a task: false for a default constructed or
    /// moved from handle, or once wait() returned.
    explicit operator bool() const noexcept { return p_state_ != nullptr; }

    /// Asks the work to stop: sets the stop token the work took, and runs the
    /// std::stop_callbacks registered on it here, on the calling thread. That
    /// is how work that blocks learns about the request: it registers a
    /// callback that wakes whatever it waits on. Returns whether this call
    /// made the request (false when it was made before, or the handle never
    /// held a task). Also works after wait(), as on a joined std::jthread.
    bool request_stop() noexcept { return stop_source_.request_stop(); }

    /// The token the work gets, for other code that has to see the request or
    /// to register a std::stop_callback; an empty token for a handle that
    /// never held a task.
    [[ nodiscard ]] std::stop_token get_stop_token() const noexcept { return stop_source_.get_token(); }

    /// Whether the work has ended and its function object is destroyed (or the
    /// handle is empty). Does not block.
    [[ nodiscard ]] bool finished() const noexcept { return !p_state_ || p_state_->ended(); }

    /// Blocks until the work has ended, its function object is destroyed and
    /// the thread that ran it has left the task's code, then leaves the handle
    /// empty. Does nothing on an empty handle. Does not ask the work to stop.
    /// The task's own work must not wait for its task (by a wait(), or by
    /// destroying or assigning to the handle): that would wait for itself, so
    /// it terminates the process, as a std::jthread that joins itself does.
    void wait() noexcept
    {
        if ( !p_state_ )
            return;
        if ( PSI_UNLIKELY( p_state_->would_wait_for_itself() ) )
        {
            BOOST_ASSERT_MSG( false, "A long task waits for itself: it would never end" );
            std::terminate();
        }
        std::exchange( p_state_, nullptr )->join_and_free();
    }

private:
    friend struct detail::long_task_access;

    long_task( detail::long_task_state & state, std::stop_source && stop_source ) noexcept
        : p_state_{ &state }, stop_source_{ std::move( stop_source ) } {}

    void stop_and_wait() noexcept
    {
        if ( p_state_ )
        {
            request_stop();
            wait();
        }
    }

    detail::long_task_state * p_state_    { nullptr };
    std::stop_source          stop_source_{ std::nostopstate };
}; // class long_task

/// What start_long_task() returns: the handle of the started task, or the
/// error. Used as psi::err's fallible_result is: a result that is not checked
/// throws its error when it is used or destroyed. Check it with
/// `if ( !std::move( result ) )`, or take the handle out with
/// `long_task task{ std::move( result ) }` (or by initialising it with the
/// call) to have the error thrown.
using long_task_result = err::fallible_result<long_task, os_error>;

namespace detail
{
/// The platform's own code for an allocation that failed.
[[ nodiscard ]] inline os_error out_of_memory() noexcept
{
#ifdef _WIN32
    return os_error{ boost::winapi::ERROR_NOT_ENOUGH_MEMORY_ };
#else
    return os_error{ ENOMEM };
#endif
}

/// The part of every shop's start_long_task() that does not depend on the
/// platform: builds the task's allocation with the work's function object
/// and the Runner, and starts it through Runner::start(). Work that does not
/// start is destroyed without running, here on the calling thread, and the
/// result holds the error.
template <typename Runner, typename F>
long_task_result start_long_task( F && work ) noexcept( nothrow_long_task_construction<F> )
{
    using Work  = std::decay_t<F>;
    using Block = long_task_block<Runner, Work>;
    static_assert( is_long_task_work<Work>, "The work of a long task has to be noexcept" );

    // std::stop_source allocates its shared state, and throws if it cannot.
    std::stop_source stop_source{ std::nostopstate };
    BOOST_TRY
    {
        stop_source = std::stop_source{};
    }
    BOOST_CATCH( ... )
    {
        return out_of_memory();
    }
    BOOST_CATCH_END

    auto * const p_block{ new ( std::nothrow ) Block( stop_source.get_token() ) };
    if ( PSI_UNLIKELY( !p_block ) )
        return out_of_memory();
    {
        struct free_on_throw
        {
            Block * p_block;
            ~free_on_throw() noexcept { delete p_block; }
        } guard{ p_block };
        std::construct_at( &p_block->work, std::forward<F>( work ) );
        guard.p_block = nullptr;
    }

    if ( auto const error{ p_block->runner.start( *p_block ) }; PSI_UNLIKELY( error.value != os_error::no_error ) )
    {
        std::destroy_at( &p_block->work );
        delete p_block;
        return error;
    }
    return long_task_access::make( *p_block, std::move( stop_source ) );
}

inline long_task long_task_access::make( long_task_state & state, std::stop_source && stop_source ) noexcept
{
    return long_task{ state, std::move( stop_source ) };
}
} // namespace detail

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
