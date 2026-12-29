////////////////////////////////////////////////////////////////////////////////
/// libuv thread-pool implementation of psi::sweater for Node.js embedders.
///
/// Uses `uv_queue_work` on the embedder's event loop so in-flight async work
/// is visible to libuv (no hand-rolled loop keep-alive). The after-work
/// callback runs on the loop thread — suitable for promise resolution without
/// a separate TaskRunner hop when the consumer wires `fire_with_after`.
////////////////////////////////////////////////////////////////////////////////
#pragma once
//------------------------------------------------------------------------------
#include "../coroutine_awaiters.hpp"
#include "../detail/config.hpp"
#include "../dispatch_tracking.hpp"
#include "../detail/long_task_thread.hpp"
#include "../threading/future.hpp"
#include "../threading/hardware_concurrency.hpp"
#include "../threading/thread.hpp"

#include <boost/assert.hpp>
#include <boost/core/no_exceptions_support.hpp>

#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include <uv.h>
//------------------------------------------------------------------------------
namespace psi::sweater::libuv
{
//------------------------------------------------------------------------------

using hardware_concurrency_t = thrd_lite::hardware_concurrency_t;

class shop : public with_counted_awaitables<shop>
{
public:
    using iterations_t = std::uint32_t;

    shop() noexcept = default;

    /// Must be called on the loop's own thread (it installs the async handle
    /// that off-loop spread_the_sweat callers use to reach the loop).
    void bind_loop( uv_loop_t * loop ) noexcept;

    /// Must be called on the loop thread, before the loop is closed (libuv
    /// asserts on open handles in uv_loop_close). Safe to call when never/
    /// no-longer bound.
    /// The host must quiesce dispatchers first: no spread_the_sweat /
    /// fire_with_after / submit_raw call (and so no co_await on this shop) may
    /// be in flight or start concurrently with (or after) this call. What was
    /// fired with fire_and_forget() can be waited for with wait_until_idle(),
    /// also on the loop thread; the rest needs the loop to run until it is done.
    /// The close completes, and the loop is done with the fired requests, in
    /// later iterations of the loop. Both use the shop, so it must live until
    /// uv_run( loop, UV_RUN_DEFAULT ) has returned after this call.
    void unbind_loop() noexcept;

    [[ nodiscard ]] uv_loop_t * loop() const noexcept { return loop_.load( std::memory_order_relaxed ); }

    PSI_SWEATER_PURE
    static hardware_concurrency_t number_of_workers() noexcept;

    /// GCD dispatch_apply / Windows TP equivalent — synchronous parallel loop.
    ///
    /// Chunks via `chunked_spread`. Only `uv_async_send` is thread-safe in
    /// libuv, so chunks are queued on the loop thread: directly when the
    /// caller IS the loop thread, otherwise through an MPSC request list +
    /// the async bridge handle installed by `bind_loop`.
    ///
    /// The caller participates: it runs the tail chunk inline, then steals
    /// back and runs inline every chunk the pool has not picked up (claims
    /// are serialized against the loop thread by a per-spread spin lock: not
    /// yet queued chunks are claimed outright, already queued ones via
    /// `uv_cancel`, which succeeds only for work still sitting in the pool
    /// queue — so each chunk executes exactly once, here or on a worker).
    /// This guarantees forward progress even when called from a pool worker
    /// with the pool fully saturated — the call can never deadlock waiting
    /// on slots it occupies; it degrades toward serial execution exactly as
    /// far as the pool is busy.
    ///
    /// If no loop is bound or only one chunk is needed, runs serially.
    template <typename F>
    bool spread_the_sweat( iterations_t const iterations, F && work, iterations_t /*parallelizable_count*/ = 1 ) noexcept
    {
        static_assert( noexcept( work( iterations_t{ 0 }, iterations ) ), "F must be noexcept" );
        spread_impl
        (
            iterations,
            std::addressof( work ),
            []( void const * const p_work, iterations_t const start, iterations_t const end ) noexcept
            {
                using Functor = std::remove_reference_t<F>;
                ( *const_cast<Functor *>( static_cast<Functor const *>( p_work ) ) )( start, end );
            }
        );
        return true;
    }

    /// Fire `work` on the libuv thread pool (no loop-thread after callback).
    /// Must be called on the loop thread, as fire_with_after(). wait_until_idle()
    /// counts the work until the worker has run and destroyed it, so also the loop
    /// thread can wait for it. Returns false when no loop is bound or the request
    /// cannot be allocated or queued.
    template <typename F>
    bool fire_and_forget( F && work ) noexcept( std::is_nothrow_constructible_v<std::remove_reference_t<F>, F &&> )
    {
        using Functor = std::remove_reference_t<F>;
        static_assert( noexcept( std::declval<Functor &>()() ), "Work must be noexcept" );

        struct ctx : fired_request
        {
            explicit ctx( shop & owner, F && work_source ) noexcept( std::is_nothrow_constructible_v<Functor, F &&> )
                : fired_request{ .req = {}, .pool = &owner }, work( std::forward<F>( work_source ) ) {}
           ~ctx() noexcept {}

            union { Functor work; }; // the worker destroys it, the loop thread the rest
        };

        if ( !ready_to_fire() ) [[ unlikely ]]
        {
            return false;
        }
        auto * const state{ new ( std::nothrow ) ctx{ *this, std::forward<F>( work ) } };
        if ( !state ) [[ unlikely ]]
        {
            return false;
        }
        state->req.data = state;
        detail::in_flight_inc();
        if ( uv_queue_work(
                 loop(),
                 &state->req,
                 []( uv_work_t * const req ) noexcept
                 {
                     auto & fired{ static_cast<ctx *>( req->data )->work };
                     fired();
                     std::destroy_at( &fired );
                     detail::in_flight_dec();
                 },
                 []( uv_work_t * const req, int /*status*/ ) noexcept
                 {
                     auto * const self{ static_cast<ctx *>( req->data ) };
                     self->pool->queue_raw_requests(); // what the work handed to submit_raw()
                     delete self;
                 }
             ) != 0 ) [[ unlikely ]]
        {
            detail::in_flight_dec();
            std::destroy_at( &state->work );
            delete state;
            return false;
        }
        return true;
    }

    /// Run `work` on the libuv pool; `after` on the bound loop thread.
    /// Must be called ON the loop thread (`uv_queue_work` is not thread-safe;
    /// off-loop dispatch is what spread_the_sweat's async bridge is for).
    /// wait_until_idle() counts it until `after` has run, for which the loop has
    /// to run: the loop thread must not wait for it. Returns false when no loop is
    /// bound or the request cannot be allocated or queued.
    template <typename Work, typename After>
    bool fire_with_after( Work && work, After && after ) noexcept
    (
        std::is_nothrow_constructible_v<std::remove_reference_t<Work >, Work  &&> &&
        std::is_nothrow_constructible_v<std::remove_reference_t<After>, After &&>
    )
    {
        static_assert( noexcept( std::declval<Work &>()() ), "Work must be noexcept" );
        static_assert( noexcept( std::declval<After &>()() ), "After must be noexcept" );

        struct ctx
        {
            std::remove_reference_t<Work>  work;
            std::remove_reference_t<After> after;
            uv_work_t                      req{};
            shop                         * pool{};
        };

        if ( !ready_to_fire() ) [[ unlikely ]]
        {
            return false;
        }
        auto * const state{ new ( std::nothrow ) ctx{ std::forward<Work>( work ), std::forward<After>( after ), {}, this } };
        if ( !state )
        {
            return false;
        }
        state->req.data = state;
        detail::in_flight_inc();
        if ( uv_queue_work(
                 loop(),
                 &state->req,
                 []( uv_work_t * const req ) noexcept
                 {
                     static_cast<ctx *>( req->data )->work();
                 },
                 []( uv_work_t * const req, int /*status*/ ) noexcept
                 {
                     auto * const self{ static_cast<ctx *>( req->data ) };
                     self->after();
                     self->pool->queue_raw_requests(); // what the work handed to submit_raw()
                     delete self;
                     detail::in_flight_dec(); // last: what the work captured is gone once the count says so
                 }
             ) != 0 )
        {
            detail::in_flight_dec();
            delete state;
            return false;
        }
        return true;
    }

    /// Runs `work` on the libuv pool and puts what it returns into a slot that
    /// the caller keeps (thrd_lite::result_slot, threading/future.hpp): see
    /// generic.hpp's dispatch_lite( slot, work ). Nothing is allocated for the
    /// result; the work request is allocated. A failure to queue the work
    /// arrives in the slot as an exception. Like fire_with_after(), which it
    /// uses, it must be called on the bound loop thread. The loop thread may
    /// wait for the slot: the work runs on a pool worker.
    template <typename T, typename F>
    void dispatch_lite( thrd_lite::result_slot<T> & slot, F && work ) noexcept
    {
        static_assert( std::is_same_v<T, std::invoke_result_t<std::decay_t<F> &>>, "The slot holds what the work returns" );
        slot.expect_result();
        BOOST_TRY
        {
            auto const queued
            {
                fire_and_forget
                (
                    [ p_slot = &slot, f = std::forward<F>( work ) ]() mutable noexcept
                    {
                        p_slot->run( f );
                    }
                )
            };
            if ( !queued ) [[ unlikely ]]
            {
                slot.set_exception( std::make_exception_ptr( std::bad_alloc() ) );
            }
        }
        BOOST_CATCH( ... ) // the work did not move: it was not queued
        {
            slot.set_exception( std::current_exception() );
        }
        BOOST_CATCH_END
    }

    /// Queues one call of `fn( context )` on the libuv pool (see
    /// coroutine_awaiters.hpp). May be called on any thread. Returns false when
    /// no loop is bound or the request cannot be allocated: a libuv work
    /// request has to live until the loop is done with it, so, unlike on the
    /// other shops, every call allocates one.
    ///
    /// Only the loop thread may call uv_queue_work(), so a call from another
    /// thread reaches the pool through the loop: the loop has to be running.
    /// A call made by work that fire_and_forget(), fire_with_after() or
    /// submit_raw() put on the pool is picked up when that work ends, and a call
    /// made by a chunk of a spread_the_sweat() of the loop thread is picked up
    /// when the spread returns. A call from any other thread needs a loop that
    /// something else keeps alive, because the handle that wakes it does not.
    ///
    /// spread_async() and when_all() are built on this. Their coroutine goes on
    /// on the participant that finishes last, not on the loop thread, and the
    /// awaiting thread, the loop thread included, runs chunks too. Without a
    /// bound loop everything runs on the awaiting thread.
    template <void ( * fn )( void * ) noexcept>
    bool submit_raw( void * const context ) noexcept
    {
        return submit_raw_request( []( uv_work_t * const req ) noexcept { fn( req->data ); }, context );
    }

    /// Starts work that may run long or block on a thread of its own, outside
    /// the libuv pool, whose few threads (four by default) it would otherwise
    /// hold (see long_task.hpp). The thread is joined by the task's handle.
    /// Static, like on the other implementations: a task needs no bound loop.
    /// May be called on any thread. The work is invoked with a std::stop_token
    /// if it takes one. Returns the handle, or the error (os_error, what the system
    /// reported) when the thread cannot be started (see long_task_result).
    template <typename F>
    static long_task_result start_long_task( F && work ) noexcept( detail::nothrow_long_task_construction<F> )
    {
        return detail::start_long_task<detail::long_task_thread>( std::forward<F>( work ) );
    }

    /// libuv's threads belong to the whole process and libuv offers no access to
    /// them: neither can be set, and both calls return false.
    using cpu_affinity_mask = thrd_lite::thread::affinity_mask;
    bool set_priority( thrd_lite::priority /*new_priority*/ ) noexcept { return false; }
    bool set_affinity( cpu_affinity_mask const & /*new_affinity*/ ) noexcept { return false; }

private:
    // What the loop thread still needs of a fired item once it has run.
    struct fired_request
    {
        uv_work_t   req ;
        shop      * pool;
    };

    // Whether a loop is bound (it is not when bind_loop() failed). Loop thread only.
    [[ nodiscard ]] bool ready_to_fire() const noexcept
    {
        if ( !loop() ) [[ unlikely ]]
        {
            return false;
        }
#ifndef NDEBUG
        auto self_thread{ uv_thread_self() };
        BOOST_ASSERT_MSG( uv_thread_equal( &self_thread, &loop_thread_ ), "work must be fired on the bound loop thread (uv_queue_work is not thread-safe)" );
#endif
        return true;
    }

    struct spread_node; // single-allocation per-spread state, defined in libuv.cpp
    struct raw_request; // one submit_raw() call, defined in libuv.cpp

    using spread_invoke_t = void (*)( void const * p_work, iterations_t start, iterations_t end ) /*noexcept*/;

    /// The F-independent bulk of spread_the_sweat (defined in libuv.cpp).
    void spread_impl( iterations_t iterations, void const * p_work, spread_invoke_t invoke ) noexcept;

    /// Loop thread only.
    void queue_chunks( spread_node * node ) noexcept;

    [[ nodiscard ]] bool submit_raw_request( uv_work_cb run, void * context ) noexcept;
    /// Loop thread only.
    [[ nodiscard ]] bool queue_raw_request ( raw_request & ) noexcept;
    /// Hands the submit_raw() calls of other threads to the pool. Loop thread only.
    void queue_raw_requests() noexcept;

    static void raw_after_cb   ( uv_work_t  * req, int status ) noexcept;
    static void spread_work_cb ( uv_work_t  * req ) noexcept;
    static void spread_after_cb( uv_work_t  * req, int status ) noexcept;
    static void on_spread_async( uv_async_t * handle ) noexcept;

private:
    // `loop_` is written on the loop thread (bind_loop / unbind_loop) and read
    // from arbitrary threads (spread_the_sweat / fire_with_after) — atomic to
    // keep those reads well-defined. Atomicity alone does NOT make teardown
    // safe against still-running calls (a caller could load the pointer just
    // before unbind_loop closes the bridge): the host must quiesce dispatchers
    // before unbinding — see unbind_loop().
    std::atomic<uv_loop_t *>   loop_        { nullptr };
    uv_thread_t                loop_thread_ {};
    uv_async_t                 async_       {};
    std::atomic<spread_node *> pending_     { nullptr }; // MPSC list of off-loop spread requests
    std::atomic<raw_request *> pending_raw_ { nullptr }; // MPSC list of off-loop submit_raw() calls
}; // class shop

//------------------------------------------------------------------------------
} // namespace psi::sweater::libuv
//------------------------------------------------------------------------------
