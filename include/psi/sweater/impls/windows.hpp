////////////////////////////////////////////////////////////////////////////////
///
/// \file windows.hpp
/// -----------------
///
/// Windows Thread Pool API implementation of psi::sweater.
/// Uses the default system thread pool (NULL TP_CALLBACK_ENVIRON) so no
/// per-instance state is needed — shop is stateless, like the apple.hpp impl.
/// Long tasks (long_task.hpp) run on the same pool, as callbacks marked as
/// running long (windows_long_task_work).
///
/// (c) Copyright Domagoj Saric 2016 - 2025.
///
/// SPDX-License-Identifier: MIT
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
#include "../detail/config.hpp"
#include "../dispatch_tracking.hpp"
#include "../fired_work.hpp"
#include "../detail/process_exit.hpp"
#include "../long_task.hpp"
#include "../coroutine_awaiters.hpp"
#include "../spread_chunked.hpp"
#include "../threading/hardware_concurrency.hpp"

#include <boost/assert.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
#include <type_traits>

#ifndef WIN32_LEAN_AND_MEAN
#   define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <threadpoolapiset.h>
//------------------------------------------------------------------------------
namespace psi::sweater::detail
{
//------------------------------------------------------------------------------

/// The runner of a long task (see long_task_block) for the windows shop: a
/// work object of the process's default thread pool, the pool that the short
/// work and the spreads also use. Its callback is marked as running long
/// (SetThreadpoolCallbackRunsLong), which tells the pool that the callback
/// may not return soon, so that the pool can add threads for other work
/// sooner. Each long task holds a thread of the pool for its whole life, and
/// the pool has a limit for the whole process (500 threads by the
/// documentation; it stopped at 768 on a 16 core machine with Windows 11).
/// Long tasks that hold all of them leave no thread for the short work, the
/// spreads and the next long tasks, which then wait in the pool's queue (see
/// "Long tasks" in docs/guide.md). The handle waits for the work object's callback,
/// which returns only when the pool's thread has left the task's code, so the
/// module that started the task may be unloaded right after.
class windows_long_task_work
{
public:
    windows_long_task_work() noexcept = default;
    windows_long_task_work( windows_long_task_work const & ) = delete;
    windows_long_task_work & operator=( windows_long_task_work const & ) = delete;
    ~windows_long_task_work() noexcept
    {
        if ( p_work_ )
            ::CloseThreadpoolWork( p_work_ );
    }

    [[ nodiscard ]] os_error start( long_task_state & state ) noexcept
    {
        // An environment without a pool binds the work to the default pool.
        // The work object takes what it needs from the environment when it is
        // created, so the environment may end with this call.
        TP_CALLBACK_ENVIRON environment;
        ::InitializeThreadpoolEnvironment( &environment );
        ::SetThreadpoolCallbackRunsLong  ( &environment );
        p_work_ = ::CreateThreadpoolWork
        (
            []( PTP_CALLBACK_INSTANCE, PVOID const p_state, PTP_WORK ) noexcept { static_cast<long_task_state *>( p_state )->run(); },
            &state,
            &environment
        );
        auto const error{ os_error{} }; // CreateThreadpoolWork's own error
        ::DestroyThreadpoolEnvironment( &environment );
        if ( PSI_UNLIKELY( !p_work_ ) )
            return error;
        ::SubmitThreadpoolWork( p_work_ );
        return os_error{ os_error::no_error };
    }

    [[ nodiscard ]] bool join() noexcept
    {
        // At the process exit the pool's threads are gone, and the callback
        // would never be reported as returned: the handle leaves the task
        // (and this work object) to the exit.
        if ( PSI_UNLIKELY( other_threads_ended_by_process_exit() ) )
            return false;
        ::WaitForThreadpoolWorkCallbacks( p_work_, false );
        return true;
    }

private:
    PTP_WORK p_work_{};
}; // class windows_long_task_work

//------------------------------------------------------------------------------
} // namespace psi::sweater::detail
//------------------------------------------------------------------------------
namespace psi::sweater::windows
{
//------------------------------------------------------------------------------

using hardware_concurrency_t = thrd_lite::hardware_concurrency_t;

// Stateless: fire_and_forget/dispatch/spread_the_sweat all submit to the OS's
// shared, process-wide default thread pool -- there is no per-instance worker
// thread here for the destructor to join. Destroying a shop does NOT wait for
// its already-submitted work to finish (unlike the generic implementation,
// whose worker-thread pool happens to drain to empty before honoring
// shutdown). Use wait_until_idle() to know fire_and_forget work has actually
// completed -- do not rely on end-of-scope/destruction for this.
class shop : public with_counted_awaitables<shop>, public with_fire_and_forget<shop>, public with_dispatch<shop>
{
public:
    using iterations_t = std::uint32_t;

    PSI_SWEATER_PURE
    static hardware_concurrency_t number_of_workers() noexcept
    {
        // Not hardware_concurrency_max: a static object of another file may use a
        // shop in its constructor before that one is initialised.
        return thrd_lite::get_hardware_concurrency_max();
    }

    /// GCD dispatch_apply equivalent — synchronous parallel loop.
    /// Splits into 4×number_of_workers chunks. The caller and the pool's
    /// threads take them from one counter, so the spread also completes when
    /// every thread of the pool is busy or blocked: the caller then runs all of
    /// it, and what the pool has not started by the end is cancelled.
    template <typename F>
    static bool spread_the_sweat( iterations_t const iterations, F && __restrict work, iterations_t /*parallelizable_count*/ = 1 ) noexcept
    {
        static_assert( noexcept( work( iterations, iterations ) ), "F must be noexcept" );

        if ( PSI_UNLIKELY( iterations == 0 ) )
            return true;

        iterations_t const num_workers{ number_of_workers() };
        auto         const num_chunks { std::min( iterations, 4 * num_workers ) };

        struct chunks
        {
            std::remove_reference_t<F> &    work;
            chunked_spread            const setup;
            iterations_t              const count;
            std::atomic<iterations_t>       next{ 0 };

            void run() noexcept
            {
                for ( auto chunk{ next.fetch_add( 1, std::memory_order_relaxed ) }; chunk < count; chunk = next.fetch_add( 1, std::memory_order_relaxed ) )
                {
                    auto const [start, end]{ setup.chunk_range( chunk ) };
                    work( start, end );
                }
            }
        } spread{ work, { iterations, num_chunks }, num_chunks };

        // One work object, queued once for every thread that can take part
        // besides the caller. When the system cannot create it, the caller does it all.
        auto const participants{ std::min( num_chunks, num_workers ) };
        auto const p_pool_work
        {
            ( participants > 1 )
                ? ::CreateThreadpoolWork( []( PTP_CALLBACK_INSTANCE, PVOID const p_chunks, PTP_WORK ) noexcept { static_cast<chunks *>( p_chunks )->run(); }, &spread, nullptr )
                : nullptr
        };
        if ( p_pool_work )
        {
            for ( iterations_t i{ 1 }; i < participants; ++i )
                ::SubmitThreadpoolWork( p_pool_work );
        }
        spread.run();
        if ( p_pool_work )
        {
            // Cancels the calls that have not started and waits for the others.
            ::WaitForThreadpoolWorkCallbacks( p_pool_work, true );
            ::CloseThreadpoolWork           ( p_pool_work       );
        }
        return true;
    }

    /// Queues one call of fn( context ) on the thread pool (see
    /// coroutine_awaiters.hpp); false when the pool cannot take it. Not
    /// counted by wait_until_idle().
    template <void ( * fn )( void * ) noexcept>
    static bool submit_raw( void * const context ) noexcept
    {
        return TrySubmitThreadpoolCallback
        (
            []( PTP_CALLBACK_INSTANCE, PVOID const context ) noexcept { fn( context ); },
            context,
            nullptr
        ) != FALSE;
    }

    /// Starts work that may run long or block on a thread of the default pool,
    /// as a callback marked as running long (see windows_long_task_work), so
    /// that the pool does not wait for it to return before it adds threads for
    /// the short work and the spreads. The tasks share the pool's limit on
    /// threads with all other work of the process. The work is invoked with a
    /// std::stop_token if it takes one. Returns the handle, or the error
    /// (os_error, what the system reported) when the work object cannot be
    /// created (see long_task_result).
    template <typename F>
    static long_task_result start_long_task( F && work ) noexcept( detail::nothrow_long_task_construction<F> )
    {
        return detail::start_long_task<detail::windows_long_task_work>( std::forward<F>( work ) );
    }
}; // class shop

//------------------------------------------------------------------------------
} // namespace psi::sweater::windows
//------------------------------------------------------------------------------
