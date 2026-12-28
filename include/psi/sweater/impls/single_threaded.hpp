////////////////////////////////////////////////////////////////////////////////
///
/// \file single_threaded.hpp
/// -------------------------
///
/// (c) Copyright Domagoj Saric 2019 - 2020.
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

#include "../coroutine_awaiters.hpp"
#include "../dispatch_tracking.hpp"
#include "../long_task.hpp"
#if !( defined( __EMSCRIPTEN__ ) && !defined( __EMSCRIPTEN_PTHREADS__ ) )
#include "../detail/long_task_thread.hpp"
#endif
#include "../threading/future.hpp"
#include "../threading/hardware_concurrency.hpp"

#include <boost/core/no_exceptions_support.hpp>

#include <cstdint>
#include <exception>
#include <future>
#include <thread>
#include <type_traits>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::sweater::single_threaded
{
//------------------------------------------------------------------------------

class shop : public with_counted_awaitables<shop>
{
public:
    using iterations_t = std::uint32_t;

    constexpr shop() noexcept {}

    static constexpr thrd_lite::hardware_concurrency_t number_of_workers() noexcept { return 1; }

    template <typename F>
    std::true_type spread_the_sweat( iterations_t const iterations, F && __restrict work, iterations_t /*const parallelizable_iterations_count: unused, there is one thread*/ = 1 ) noexcept( noexcept( std::declval< F >()( 0, 42 ) ) )
    {
        if ( PSI_LIKELY( iterations ) )
            work( static_cast< iterations_t >( 0 ), iterations );
        return {};
    }

    /// There are no workers to queue on: always false (see coroutine_awaiters.hpp),
    /// so the awaitables run on the calling thread and never suspend.
    template <void ( * fn )( void * ) noexcept>
    static constexpr bool submit_raw( void * ) noexcept { return false; }

    /// Never refuses the work (the std::true_type is there so that every shop has the same interface).
    /// Throws when the thread cannot be started.
    template <typename F>
    static std::true_type fire_and_forget( F && work )
    {
        static_assert( noexcept( std::declval<std::decay_t<F> &>()() ), "Fire and forget work has to be noexcept" );
#   if defined( __EMSCRIPTEN__ ) && !defined( __EMSCRIPTEN_PTHREADS__ )
        work();
#   else
        // The thread destroys the closure after the call, in reverse order of the
        // captures: the work is counted until its copy is gone. A closure whose
        // thread did not start stops counting, too.
        std::thread( [ counted = in_flight{}, w = std::forward<F>( work ) ]() mutable noexcept { w(); } ).detach();
#   endif
        return {};
    }

    /// Runs <VAR>work</VAR> as fire_and_forget() does and puts what it returns
    /// into a slot that the caller keeps (thrd_lite::result_slot,
    /// threading/future.hpp): see generic.hpp's dispatch_lite( slot, work ). A
    /// failure to start the work arrives in the slot as an exception.
    template <typename T, typename F>
    static void dispatch_lite( thrd_lite::result_slot<T> & slot, F && work ) noexcept
    {
        static_assert( std::is_same_v<T, std::invoke_result_t<std::decay_t<F> &>>, "The slot holds what the work returns" );
        slot.expect_result();
        BOOST_TRY
        {
            fire_and_forget
            (
                [ p_slot = &slot, f = std::forward<F>( work ) ]() mutable noexcept
                {
                    p_slot->run( f );
                }
            );
        }
        BOOST_CATCH( ... ) // the work did not move or its thread did not start: the work does not run
        {
            slot.set_exception( std::current_exception() );
        }
        BOOST_CATCH_END
    }

    template <typename F>
    static auto dispatch( F && work )
    {
#   if defined( __EMSCRIPTEN__ ) && !defined( __EMSCRIPTEN_PTHREADS__ )
        using result_t = std::invoke_result_t< F >;
        std::promise< result_t > promise;
        std::future < result_t > future( promise.get_future() );
        fire_and_forget
        (
            [promise = std::move( promise ), work = std::forward<F>( work )]
            () mutable noexcept
            {
                try
                {
                    if constexpr ( std::is_same_v<result_t, void> )
                    {
                        work();
                        promise.set_value();
                    }
                    else
                    {
                        promise.set_value( work() );
                    }
                }
                catch( ... )
                {
                    promise.set_exception( std::current_exception() );
                }
                
            }
        );
        return future;
#   else
        return std::async( std::launch::async | std::launch::deferred, std::forward<F>( work ) );
#   endif
    }

    /// Starts work that may run long or block on a thread of its own, joined
    /// by the task's handle (see long_task.hpp). Without threads (Emscripten
    /// without pthreads) a task cannot start: blocking work run in place would
    /// never return. With Emscripten's pthreads, a new thread only starts once
    /// the browser's main thread yields to its event loop (unless the build
    /// creates its pool of workers up front, PTHREAD_POOL_SIZE): the main
    /// thread must not wait for a task it has just started. Returns the
    /// handle, or the error (os_error: ENOTSUP) when the task cannot start
    /// (see long_task_result).
    template <typename F>
    static long_task_result start_long_task( F && work ) noexcept( detail::nothrow_long_task_construction<F> )
    {
#   if defined( __EMSCRIPTEN__ ) && !defined( __EMSCRIPTEN_PTHREADS__ )
        return detail::start_long_task<no_threads_for_long_tasks>( std::forward<F>( work ) );
#   else
        return detail::start_long_task<detail::long_task_thread>( std::forward<F>( work ) );
#   endif
    }

private:
#   if !( defined( __EMSCRIPTEN__ ) && !defined( __EMSCRIPTEN_PTHREADS__ ) )
    // A fired item, counted for wait_until_idle() while this lives.
    class in_flight
    {
    public:
        in_flight(                          ) noexcept { detail::in_flight_inc(); }
        in_flight( in_flight && other       ) noexcept : counts_{ std::exchange( other.counts_, false ) } {}
        in_flight( in_flight const &        ) = delete;
       ~in_flight(                          ) noexcept { if ( counts_ ) detail::in_flight_dec(); }

    private:
        bool counts_{ true };
    }; // class in_flight
#   else
    // The runner of a long task (see long_task_block) where there are no
    // threads: every start fails.
    struct no_threads_for_long_tasks
    {
        [[ nodiscard ]] static os_error start( detail::long_task_state & ) noexcept { return os_error{ ENOTSUP }; }
        [[ nodiscard ]] static bool join() noexcept { return true; }
    };
#   endif
}; // class shop

//------------------------------------------------------------------------------
} // namespace psi::sweater::single_threaded
//------------------------------------------------------------------------------
