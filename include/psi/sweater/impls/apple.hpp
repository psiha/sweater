////////////////////////////////////////////////////////////////////////////////
///
/// \file apple.hpp
/// ---------------
///
/// (c) Copyright Domagoj Saric 2016 - 2023.
///
/// SPDX-License-Identifier: MIT
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
#include "../detail/config.hpp"
#include "../threading/hardware_concurrency.hpp"
#include "../coroutine_awaiters.hpp"
#include "../spread_chunked.hpp"
#include "../dispatch_tracking.hpp"
#include "../fired_work.hpp"
#include "../long_task.hpp"

#include <boost/assert.hpp>
#include <algorithm>
#include <cstdint>
#include <new>
#include <thread>
#include <type_traits>

#include <dispatch/dispatch.h>
#include <TargetConditionals.h>
//------------------------------------------------------------------------------
namespace psi::sweater::detail
{
//------------------------------------------------------------------------------

/// The runner of a long task (see long_task_block) for the apple shop: a
/// serial dispatch queue of the task's own. GCD runs a serial queue on an
/// overcommitting thread, one that it adds even when every core is busy,
/// outside the width of the global queues. The queue is released as soon as
/// the work is queued, and goes away once the work has run. The work is
/// queued in a dispatch group, and the handle waits for the group: GCD leaves
/// the group only after the work's function returned, so the module that
/// started the task may be unloaded right after.
/// GCD's threads, the overcommitting ones included, come from the kernel's
/// work queue, which has a limit for the whole process (kern.wq_max_threads,
/// 512 by default) shared with all other GCD work: long tasks that hold that
/// many threads leave none for the short work and the spreads, and the next
/// tasks wait in their queues for a thread.
class gcd_long_task_queue
{
public:
    gcd_long_task_queue() noexcept = default;
    gcd_long_task_queue( gcd_long_task_queue const & ) = delete;
    gcd_long_task_queue & operator=( gcd_long_task_queue const & ) = delete;
#if !OS_OBJECT_USE_OBJC_RETAIN_RELEASE // (with ARC the group is released with the member)
    ~gcd_long_task_queue() noexcept
    {
        if ( group_ )
            dispatch_release( group_ );
    }
#endif

    [[ nodiscard ]] os_error start( long_task_state & state ) noexcept
    {
        auto const queue{ dispatch_queue_create( "psi.sweater.long_task", dispatch_queue_attr_make_with_qos_class( DISPATCH_QUEUE_SERIAL, QOS_CLASS_DEFAULT, 0 ) ) };
        // GCD reports a failed creation with a null object and no code: the
        // only reason it has is memory.
        if ( PSI_UNLIKELY( !queue ) )
            return detail::out_of_memory();
        group_ = dispatch_group_create();
        if ( PSI_LIKELY( group_ ) )
            dispatch_group_async_f( group_, queue, &state, []( void * const p_state ) noexcept { static_cast<long_task_state *>( p_state )->run(); } );
#   if !OS_OBJECT_USE_OBJC_RETAIN_RELEASE // (with ARC the queue is released at the end of the scope)
        dispatch_release( queue );
#   endif
        return group_ ? os_error{ os_error::no_error } : detail::out_of_memory();
    }

    [[ nodiscard ]] bool join() noexcept
    {
        dispatch_group_wait( group_, DISPATCH_TIME_FOREVER );
        return true;
    }

private:
    dispatch_group_t group_{};
}; // class gcd_long_task_queue

//------------------------------------------------------------------------------
} // namespace psi::sweater::detail
//------------------------------------------------------------------------------
namespace psi::sweater::apple
{
//------------------------------------------------------------------------------

// Stateless: fire_and_forget/dispatch/spread_the_sweat all submit to GCD's
// shared, process-wide global dispatch queue -- there is no per-instance
// worker thread here for the destructor to join. Destroying a shop does NOT
// wait for its already-submitted work to finish (unlike the generic
// implementation, whose worker-thread pool happens to drain to empty before
// honoring shutdown). Use wait_until_idle() to know fire_and_forget work has
// actually completed -- do not rely on end-of-scope/destruction for this.
class shop : public with_counted_awaitables<shop>, public with_fire_and_forget<shop>, public with_dispatch<shop>
{
public:
    using iterations_t = std::uint32_t;

    // http://newosxbook.com/articles/GCD.html
    // http://www.idryman.org/blog/2012/08/05/grand-central-dispatch-vs-openmp
    PSI_SWEATER_PURE
    static thrd_lite::hardware_concurrency_t number_of_workers() noexcept
    {
        // Not hardware_concurrency_max: a static object of another file may use a
        // shop in its constructor before that one is initialised.
        auto const workers{ thrd_lite::get_hardware_concurrency_max() };
        BOOST_ASSERT_MSG( workers == std::thread::hardware_concurrency(), "Hardware concurrency changed at runtime!?" );
#   if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
        BOOST_ASSUME( workers <= PSI_SWEATER_MAX_HARDWARE_CONCURRENCY );
#   endif
        return workers;
    }

    template <typename F>
    static std::true_type spread_the_sweat( iterations_t const iterations, F && work, iterations_t /*parallelizable_iterations_count: unused, the system's pool chooses its own split*/ = 1 ) noexcept
    {
        static_assert( noexcept( work( iterations, iterations ) ), "F must be noexcept" );

        // "...make the number of iterations at least three times the total number of cores on the system."
        // https://developer.apple.com/documentation/apple-silicon/tuning-your-code-s-performance-for-apple-silicon
        // http://wanderingcoder.net/2021/02/25/libdispatch-douchebag
        // ...so we make it 4 (to be turned into a parameter if needed later)
        // but not larger (or simply <VAR>iterations</VAR>) to also mitigate
        // GCD (internal dispatch_apply loop) overheads.
        iterations_t const number_of_chunks{ 4U * number_of_workers() };
        auto /*const*/ worker
        {
            [
                &work,
                setup = chunked_spread{ iterations, number_of_chunks }
            ]
            ( std::size_t const chunk ) noexcept
            {
                auto const [ start, end ]{ setup.chunk_range( static_cast<iterations_t>( chunk ) ) };
                work( start, end );
            }
        };
        /// \note dispatch_apply delegates to dispatch_apply_f so we avoid the
        /// extra layer.
        ///                                   (04.10.2016.) (Domagoj Saric)
        dispatch_apply_f
        (
            std::min( number_of_chunks, iterations ),
            high_priority_queue,
            const_cast<void *>( static_cast<void const *>( &worker ) ),
            []( void * const p_context, std::size_t const chunk ) noexcept
            {
                auto & __restrict the_worker{ *static_cast<decltype( worker ) *>( p_context ) };
                the_worker( chunk );
            }
        );
        return {};
    }

    /// Queues one call of fn( context ) on GCD's global queue (see
    /// coroutine_awaiters.hpp). Never refuses; not counted by wait_until_idle().
    template <void ( * fn )( void * ) noexcept>
    static bool submit_raw( void * const context ) noexcept
    {
        dispatch_async_f( default_queue, context, fn );
        return true;
    }

    /// Starts work that may run long or block on a serial dispatch queue of
    /// its own (see detail::gcd_long_task_queue), so that the task does not
    /// take a share of the width of the global queues that the short work and
    /// the spreads run on (see long_task.hpp). The work is invoked with a
    /// std::stop_token if it takes one. Returns the handle, or the error
    /// (os_error, what the system reported) when the queue or the group cannot
    /// be created (see long_task_result).
    template <typename F>
    static long_task_result start_long_task( F && work ) noexcept( detail::nothrow_long_task_construction<F> )
    {
        return detail::start_long_task<detail::gcd_long_task_queue>( std::forward<F>( work ) );
    }

private:
    static dispatch_queue_t const default_queue      ;
    static dispatch_queue_t const high_priority_queue;
}; // class shop

__attribute__(( weak )) dispatch_queue_t const shop::default_queue      ( dispatch_get_global_queue( QOS_CLASS_DEFAULT       , 0 ) );
__attribute__(( weak )) dispatch_queue_t const shop::high_priority_queue( dispatch_get_global_queue( QOS_CLASS_USER_INITIATED, 0 ) );

//------------------------------------------------------------------------------
} // namespace psi::sweater::apple
//------------------------------------------------------------------------------
