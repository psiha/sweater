////////////////////////////////////////////////////////////////////////////////
///
/// \file generic.hpp
/// -----------------
///
/// (c) Copyright Domagoj Saric 2016 - 2023.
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
#include "generic_config.hpp"

#include "../queues/mpmc_moodycamel.hpp"
#include "../dispatch_tracking.hpp"
#include "../detail/long_task_thread.hpp"
#include "../threading/future.hpp"
#if PSI_SWEATER_HAS_OUTCOME
#include "../threading/outcome_future.hpp"
#endif
#include "../threading/hardware_concurrency.hpp"
#include "../threading/cpp/spin_lock.hpp"
#include "../threading/semaphore.hpp"
#include "../threading/thread.hpp"

#include <boost/core/no_exceptions_support.hpp>
#include <boost/config_ex.hpp>
#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
#include <psi/vm/containers/fc_vector.hpp>
#endif // PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
#include <psi/functionoid/functionoid.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#if PSI_SWEATER_EXACT_WORKER_SELECTION
#include <optional>
#endif
#if !PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
#include <span>
#endif // !PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
#include <type_traits>
#if 0 // sacrifice standard conformance to avoid the overhead of system_error
#include <system_error>
#endif // disabled
//------------------------------------------------------------------------------

// This impl owns its worker threads and so offers a per-worker thread-init hook
// (events::worker_thread_init, a weak no-op a consumer may override with a
// strong definition — same mechanism as the other generic-impl event hooks).
// Impls that run on OS-managed threads we do not create (apple/GCD, windows
// thread pool) do not define this — callers must do per-task init there.
#define PSI_SWEATER_HAS_WORKER_INIT_HOOK 1

//------------------------------------------------------------------------------
namespace psi::sweater::queues { template <typename Work> class mpmc_moodycamel; }
//------------------------------------------------------------------------------
namespace psi::sweater::generic
{
//------------------------------------------------------------------------------

using hardware_concurrency_t = thrd_lite::hardware_concurrency_t;

class shop
{
public:
    using iterations_t = std::uint32_t;

#if PSI_SWEATER_HMP
    static bool hmp;

    struct hmp_clusters_info
    {
        static auto constexpr max_clusters{ 3 }; // big - medium - little / turbo - big - little (Android state of affairs)

        hardware_concurrency_t cores[ max_clusters ];
        float                  power[ max_clusters ]; // 'capacity' as in capacity aware scheduling
    }; // struct hmp_clusters_info

private:
    struct hmp_config
    {
        static auto constexpr max_clusters{ hmp_clusters_info::max_clusters };
        static auto constexpr max_power   { 128 };

        hardware_concurrency_t cores[ max_clusters ];
        std::uint8_t           power[ max_clusters ]; // 'capacity' as in capacity aware scheduling

        std::uint8_t number_of_clusters;
    }; // struct hmp_config

    static hmp_config hmp_clusters;

public:
#else
    static bool constexpr hmp{ false };
#endif

#if PSI_SWEATER_SPIN_BEFORE_SUSPENSION
    static std::uint32_t worker_spin_count;
#if PSI_SWEATER_USE_CALLER_THREAD
    static std::uint32_t caller_spin_count;
#endif // PSI_SWEATER_USE_CALLER_THREAD
#endif // PSI_SWEATER_SPIN_BEFORE_SUSPENSION

private:
    struct worker_traits : psi::functionoid::default_traits
    {
        static constexpr auto copyable    = psi::functionoid::support_level::na     ;
        static constexpr auto moveable    = psi::functionoid::support_level::nofail ;
        static constexpr auto destructor  = psi::functionoid::support_level::trivial;
        static constexpr auto is_noexcept = true;
        static constexpr auto rtti        = false;
    }; // struct worker_traits

    // TODO
    // http://www.1024cores.net/home/lock-free-algorithms/eventcounts
    // https://github.com/facebook/folly/blob/master/folly/experimental/EventCount.h

    // A piece of a spread: its participants run the pieces they claim
    // synchronously and know when they are done, so a piece arrives nowhere
    // (see spread_slot in generic.cpp).
    struct spread_work_base
    {
        void const         * p_work              ;
        iterations_t         start_iteration     ;
        iterations_t         end_iteration       ;
#   if PSI_SWEATER_EXACT_WORKER_SELECTION && !defined( _WIN32 ) && !defined( NDEBUG ) && 0 //...mrmlj...only for debugging and overflows work_t's SBO storage
        worker_thread      * p_thread;
#   endif // PSI_SWEATER_EXACT_WORKER_SELECTION
    }; // struct spread_work_base

    using work_t = psi::functionoid::callable<void(), worker_traits>;

    using my_queue = queues::mpmc_moodycamel<work_t>;

    struct spread_worker_template_traits : worker_traits
    {
        static constexpr auto copyable = psi::functionoid::support_level::trivial;
        static constexpr auto moveable = psi::functionoid::support_level::nofail ;
    }; // struct worker_traits

    using spread_work_template_t = psi::functionoid::callable<void(), spread_worker_template_traits>;

    auto number_of_worker_threads() const noexcept;

    auto worker_loop( hardware_concurrency_t worker_index ) noexcept;

public:
    shop()         ;
   ~shop() noexcept;

    thrd_lite::hardware_concurrency_t number_of_workers() const noexcept;

    /// For GCD dispatch_apply/OMP-like parallel loops.
    /// \details Guarantees that <VAR>work</VAR> will not be called more than
    /// <VAR>iterations</VAR> times (even if number_of_workers() > iterations).
    /// \note <VAR>work</VAR> runs on the calling thread and on any of the
    /// pool's threads, also when the call is made from inside work that is
    /// itself running on the pool (a nested spread): the caller waits for
    /// iterations that other threads are running. Whatever <VAR>work</VAR>
    /// needs must therefore not depend on the calling thread: thread-local
    /// state of the caller is not visible to it, and a lock that the caller
    /// holds must not be taken by <VAR>work</VAR> - not even a shared or a
    /// recursive one, which is handed to the thread that holds it but not to
    /// another one once a writer waits for it.
    template <typename F>
    bool spread_the_sweat( iterations_t const iterations, F && __restrict work, iterations_t const parallelizable_iterations_count = 1 ) noexcept
    {
        static_assert( noexcept( work( iterations, iterations ) ), "F must be noexcept" );

        struct spread_wrapper : spread_work_base
        {
            void operator()() noexcept
            {
#           if PSI_SWEATER_EXACT_WORKER_SELECTION && !defined( _WIN32 ) && !defined( NDEBUG ) && 0 //...mrmlj...todo
                auto const tid{ ::gettid() };
                BOOST_ASSERT( tid == p_thread->thread_id );
#           endif // PSI_SWEATER_EXACT_WORKER_SELECTION
                BOOST_ASSUME( start_iteration < end_iteration );
                auto & __restrict work{ *static_cast<std::decay_t<F> *>( const_cast< void * >( p_work ) ) };
                work( start_iteration, end_iteration );
#           ifndef NDEBUG
                p_work               = nullptr;
                start_iteration = end_iteration = static_cast<iterations_t>( -1 );
#           endif // !NDEBUG
            }
        }; // struct spread_wrapper
        static_assert( std::is_standard_layout_v<spread_wrapper> ); // required for correctness of work_t::target_as() usage
#   ifdef BOOST_GCC
#       pragma GCC diagnostic push
#       pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#   endif // GCC
#   ifndef BOOST_MSVC // 16.7 ICE
        BOOST_ASSERT( spread_work_template_t{ spread_wrapper{{ .p_work = &work }} }.target_as<spread_work_base>().p_work == &work );
#   endif // BOOST_MSVC
        return spread_work( spread_wrapper{{ .p_work = &work }}, iterations, parallelizable_iterations_count );
#   ifdef BOOST_GCC
#       pragma GCC diagnostic pop
#   endif // GCC
    }

    template <typename F>
    bool fire_and_forget( F && work ) noexcept( noexcept( std::is_nothrow_constructible_v<std::remove_reference_t<F>, F &&> ) )
    {
        using Functor = std::remove_reference_t<F>;
        return create_fire_and_destroy<Functor>( std::forward<F>( work ) );
    }

    /// Run `work` then `after` sequentially on a worker thread.
    template <typename Work, typename After>
    bool fire_with_after( Work && work, After && after ) noexcept
    (
        noexcept( std::is_nothrow_constructible_v<std::remove_reference_t<Work>, Work &&> ) &&
        noexcept( std::is_nothrow_constructible_v<std::remove_reference_t<After>, After &&> ) &&
        noexcept( std::declval<Work &>()() ) &&
        noexcept( std::declval<After &>()() )
    )
    {
        return fire_and_forget(
            [w = std::forward<Work>( work ), a = std::forward<After>( after )]() mutable noexcept
            {
                w();
                a();
            }
        );
    }

    template <typename F>
    auto dispatch( F && work )
    {
        // http://scottmeyers.blogspot.hr/2013/03/stdfutures-from-stdasync-arent-special.html
        using Functor = std::remove_reference_t<F>;
        struct future_wrapper
        {
            // Note: Clang v8 and v9 think that result_t is unused
        #ifdef __clang__
        #   pragma clang diagnostic push
        #   pragma clang diagnostic ignored "-Wunused-local-typedef"
        #endif
            using result_t  = decltype( std::declval<Functor &>()() );
        #ifdef __clang__
        #   pragma clang diagnostic pop
        #endif
            using promise_t = std::promise<result_t>;
            using future_t  = std::future <result_t>;

            future_wrapper( F && work_source, future_t & future )
                :
                work( std::forward<F>( work_source ) )
            {
                future = promise.get_future();
            }

            void operator()() noexcept
            {
                BOOST_TRY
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
                BOOST_CATCH( ... )
                {
                    promise.set_exception( std::current_exception() );
                }
                BOOST_CATCH_END
            }

            Functor   work   ;
            promise_t promise;
        }; // struct future_wrapper

        typename future_wrapper::future_t future;
        auto const dispatch_succeeded( this->create_fire_and_destroy<future_wrapper>( std::forward<F>( work ), future ) );
        if ( PSI_UNLIKELY( !dispatch_succeeded ) )
        {
            typename future_wrapper::promise_t failed_promise;
            failed_promise.set_exception( std::make_exception_ptr( std::bad_alloc() ) );
            future = failed_promise.get_future();
        }
        return future;
    }

    /// Leaner alternative to dispatch(): same single-result contract, but the
    /// completion is a thrd_lite::future (futex-signaled slot) instead of a
    /// std::future (its own heap-allocated shared state + mutex/condvar) --
    /// see threading/future.hpp for the rationale.
    template <typename F>
    auto dispatch_lite( F && work )
    {
        using Functor  = std::remove_reference_t<F>;
        using result_t = decltype( std::declval<Functor &>()() );

        struct lite_wrapper
        {
            lite_wrapper( F && work_source, thrd_lite::future<result_t> & future )
                :
                work( std::forward<F>( work_source ) )
            {
                auto pair( thrd_lite::make_promise_future<result_t>() );
                promise = std::move( pair.first  );
                future  = std::move( pair.second );
            }

            void operator()() noexcept { promise.run( work ); }

            Functor                       work   ;
            thrd_lite::promise<result_t>  promise;
        }; // struct lite_wrapper

        thrd_lite::future<result_t> future;
        auto const dispatch_succeeded( this->create_fire_and_destroy<lite_wrapper>( std::forward<F>( work ), future ) );
        if ( PSI_UNLIKELY( !dispatch_succeeded ) )
        {
            auto pair( thrd_lite::make_promise_future<result_t>() );
            pair.first.set_exception( std::make_exception_ptr( std::bad_alloc() ) );
            future = std::move( pair.second );
        }
        return future;
    }

#if PSI_SWEATER_HAS_OUTCOME
    /// Third alternative to dispatch()/dispatch_lite(): completion is a
    /// thrd_lite::outcome_future (threading/outcome_future.hpp) -- get() is
    /// noexcept, the caller checks has_value()/has_exception() on the
    /// returned outcome<T> instead of catching. Opt-in
    /// (PSI_SWEATER_WITH_OUTCOME, see sweater.cmake).
    template <typename F>
    auto dispatch_outcome( F && work )
    {
        using Functor  = std::remove_reference_t<F>;
        using result_t = decltype( std::declval<Functor &>()() );

        struct outcome_wrapper
        {
            outcome_wrapper( F && work_source, thrd_lite::outcome_future<result_t> & future )
                :
                work( std::forward<F>( work_source ) )
            {
                auto pair( thrd_lite::make_outcome_promise_future<result_t>() );
                promise = std::move( pair.first  );
                future  = std::move( pair.second );
            }

            void operator()() noexcept { promise.run( work ); }

            Functor                               work   ;
            thrd_lite::outcome_promise<result_t>  promise;
        }; // struct outcome_wrapper

        thrd_lite::outcome_future<result_t> future;
        auto const dispatch_succeeded( this->create_fire_and_destroy<outcome_wrapper>( std::forward<F>( work ), future ) );
        if ( PSI_UNLIKELY( !dispatch_succeeded ) )
        {
            auto pair( thrd_lite::make_outcome_promise_future<result_t>() );
            pair.first.set_exception( std::make_exception_ptr( std::bad_alloc() ) );
            future = std::move( pair.second );
        }
        return future;
    }
#endif // PSI_SWEATER_HAS_OUTCOME

    /// Starts work that may run long or block, without taking one of the
    /// pool's workers from the compute work (see long_task.hpp). The work runs
    /// on a thread of its own, started for it and joined by its handle; it
    /// gets no worker setup (events::worker_thread_init is not called for it).
    /// Static, like on the other implementations: a task uses nothing of a
    /// shop. The work is invoked with a std::stop_token if it takes one.
    /// Returns an empty handle when the thread cannot be started. May be
    /// called on any thread, also from the pool's work.
    template <typename F>
    static long_task start_long_task( F && work ) noexcept( detail::nothrow_long_task_construction<F> )
    {
        return detail::start_long_task<detail::long_task_thread>( std::forward<F>( work ) );
    }

    using cpu_affinity_mask = thrd_lite::thread::affinity_mask;

    bool set_priority( thrd_lite::priority new_priority ) noexcept;

    bool bind_worker       ( hardware_concurrency_t worker_index, cpu_affinity_mask ) noexcept;
    bool bind_worker_to_cpu( hardware_concurrency_t worker_index, unsigned cpu_id   ) noexcept;

    void set_max_allowed_threads( hardware_concurrency_t max_threads );

    hardware_concurrency_t number_of_items() const noexcept;

#if PSI_SWEATER_HMP
    void configure_hmp( hmp_clusters_info config, std::uint8_t number_of_clusters );
#endif // PSI_SWEATER_HMP

private:
    void create_pool( hardware_concurrency_t size );

    void stop_and_destroy_pool() noexcept;

    void perform_caller_work
    (
        iterations_t                   iterations,
        spread_work_template_t const & work_part_template
    ) noexcept;

    bool spread_work
    (
        spread_work_template_t work_part_template,
        iterations_t           iterations,
        iterations_t           parallelizable_iterations_count
    ) noexcept;

    // The state of a spread, whose iterations are claimed piece by piece by the
    // caller and the workers that turn up: it lives on the caller's stack
    // (see stack_spread in generic.cpp), and the workers get to it only
    // through one of the shop's slots (spread_slot).
    struct stack_spread;
    struct spread_slot;

    bool spread_with_helpers
    (
        spread_work_template_t const & work_part_template,
        iterations_t                   iterations,
        iterations_t                   parallelizable_iterations_count,
        bool                           caller_is_worker
    ) noexcept;

    spread_slot * take_slot( bool caller_is_worker ) noexcept;

#if PSI_SWEATER_SPIN_BEFORE_SUSPENSION
    // How the caller of a spread spins for its helpers (see generic.cpp): for
    // up to rounds, and, unless patience is 0, only while a helper leaves
    // every patience rounds.
    struct join_spin_t { std::uint32_t rounds; std::uint32_t patience; };
    join_spin_t join_spin( bool caller_is_worker ) const noexcept;
#endif // PSI_SWEATER_SPIN_BEFORE_SUSPENSION

    template <typename Functor, typename ... Args>
    bool create_fire_and_destroy( Args && ... args ) noexcept
    (
        std::is_nothrow_constructible_v<Functor, Args && ...> &&
        !work_t::requires_allocation<Functor>
    )
    {
        static_assert( noexcept( std::declval<Functor &>()() ), "Fire and forget work has to be noexcept" );

        bool enqueue_succeeded;
        if constexpr( work_t::requires_allocation<Functor> )
        {
            struct self_destructed_work
            {
                self_destructed_work( Args && ... args ) : p_functor( new Functor{ std::forward<Args>( args )... } ) {}
                self_destructed_work( self_destructed_work && other ) noexcept : p_functor( other.p_functor ) { other.p_functor = nullptr; BOOST_ASSERT( p_functor ); }
                self_destructed_work( self_destructed_work const & ) = delete;
                void operator()() noexcept( noexcept( std::declval<Functor &>()() ) )
                {
                    BOOST_ASSERT( p_functor );
                    struct in_flight_guard
                    {
                        ~in_flight_guard() noexcept { detail::in_flight_dec(); }
                    } const guard{};
                    struct destructor
                    {
                        Functor * const p_work;
                        ~destructor() noexcept { delete p_work; }
                    } const eh_safe_destructor{ p_functor };
                    ( *p_functor )();
                #ifndef NDEBUG
                    p_functor = nullptr;
                #endif // NDEBUG
                } // void operator()
                void discard() noexcept { delete p_functor; } // work that will not run
                Functor * __restrict p_functor = nullptr;
            }; // struct self_destructed_work
            static_assert( std::is_trivially_destructible_v<self_destructed_work> );

            if ( PSI_UNLIKELY( this->pool_.empty() ) )
                return fire_on_a_detached_thread( self_destructed_work{ std::forward<Args>( args )... } );

#       if PSI_SWEATER_EXACT_WORKER_SELECTION
            if ( !thrd_lite::slow_thread_signals )
            {
                enqueue_succeeded = this->enqueue_fire( self_destructed_work{ std::forward<Args>( args )... } );
            }
            else
#       endif
            {
#       if !PSI_SWEATER_EXACT_WORKER_SELECTION || defined( __ANDROID__ )
                enqueue_succeeded = this->queue_.enqueue( self_destructed_work{ std::forward<Args>( args )... } );
                this->work_semaphore_.signal( 1 );
#       endif
            }
        }
        else
        {
            struct self_destructed_work
            {
                self_destructed_work( Args && ... args ) { new ( storage ) Functor{ std::forward<Args>( args )... }; }
                self_destructed_work( self_destructed_work && other ) noexcept
                (
#               if BOOST_WORKAROUND( BOOST_MSVC, BOOST_TESTED_AT( 1928 ) )
                    true
#               else
                    std::is_nothrow_move_constructible_v<Functor>
#               endif // VS 16.8 workarounds
                )
                {
                    auto & source( reinterpret_cast<Functor &>( other.storage ) );
                    new ( storage ) Functor( std::move( source ) );
                    source.~Functor();
                }
                self_destructed_work( self_destructed_work const & ) = delete;
                void operator()()
#               if !BOOST_WORKAROUND( BOOST_MSVC, BOOST_TESTED_AT( 1928 ) )
                    noexcept( noexcept( std::declval<Functor &>()() ) )
#               endif // VS 16.8 workarounds
                {
                    auto & work( reinterpret_cast<Functor &>( storage ) );
                    struct in_flight_guard
                    {
                        ~in_flight_guard() noexcept { detail::in_flight_dec(); }
                    } const guard{};
                    struct destructor
                    {
                        Functor & work;
                        ~destructor() noexcept { work.~Functor(); }
                    } eh_safe_destructor{ work };
                    work();
                } // void operator()
                void discard() noexcept { reinterpret_cast<Functor &>( storage ).~Functor(); } // work that will not run
                alignas( alignof( Functor ) ) char storage[ sizeof( Functor ) ];
            }; // struct self_destructed_work

            if ( PSI_UNLIKELY( this->pool_.empty() ) )
                return fire_on_a_detached_thread( self_destructed_work{ std::forward<Args>( args )... } );

#       if PSI_SWEATER_EXACT_WORKER_SELECTION
            if ( !thrd_lite::slow_thread_signals )
            {
                enqueue_succeeded = this->enqueue_fire( self_destructed_work{ std::forward<Args>( args )... } );
            }
            else
#       endif
            {
#       if !PSI_SWEATER_EXACT_WORKER_SELECTION || defined( __ANDROID__ )
                enqueue_succeeded = this->queue_.enqueue( self_destructed_work{ std::forward<Args>( args )... } );
                this->work_semaphore_.signal( 1 );
#       endif
            }
        }

        this->work_added( enqueue_succeeded );
        return PSI_LIKELY( enqueue_succeeded );
    }

    // A parallelism of one leaves the pool empty (the caller of a spread is the
    // one thread): a fired item then gets a detached thread of its own that
    // owns it and touches nothing of the shop, so the shop does not wait for it
    // (also not in its destructor). No thread setup: it inherits that of the
    // firing thread. A thread that cannot be started is a failed fire.
    template <typename Work>
    static bool fire_on_a_detached_thread( Work && work ) noexcept
    {
        auto const p_work{ new ( std::nothrow ) Work{ std::move( work ) } };
        if ( !p_work )
        {
            work.discard();
            return false;
        }
        detail::in_flight_inc(); // the in_flight_dec() is in the work
        thrd_lite::thread thread;
        if ( !thread.try_start( [ p_work ]() noexcept { ( *p_work )(); delete p_work; } ) )
        {
            detail::in_flight_dec();
            p_work->discard();
            delete p_work;
            return false;
        }
        thread.detach();
        return true;
    }

    void wake_all_workers() noexcept;

    // Claims and signals up to count idle workers (other than skip, if it is
    // a worker), returns the number of them - or, for a pool with only the
    // shared semaphore to signal, signals count. Waking a sleeping worker is
    // a system call, signalling one that is awake is not. The queued work the
    // caller wants them for has to be queued before the call (see the idle
    // set). With a slot, each claimed worker is handed an invitation to the
    // spread open in it, on its own queue, instead of a bare signal.
    static constexpr hardware_concurrency_t no_worker{ static_cast<hardware_concurrency_t>( -1 ) };
    hardware_concurrency_t wake_idle( hardware_concurrency_t count, hardware_concurrency_t skip = no_worker, spread_slot * p_slot = nullptr ) noexcept;

    // Queues the slot's one ticket (see spread_slot in generic.cpp): on the
    // calling worker's own queue, without a signal, if it is a worker of this
    // shop.
    void queue_ticket( spread_slot & ) noexcept;

    // Wakes up to count workers for the spread open in the slot, given
    // whether its ticket was queued just now (see generic.cpp). Returns how
    // many it woke.
    hardware_concurrency_t wake_for_spread( spread_slot &, hardware_concurrency_t count, bool ticket_queued ) noexcept;

    // The nesting rule (see generic.cpp): whether it invited a worker, left
    // the idle workers to the spread around this one, or found none idle.
    enum struct invite_result : std::uint8_t { sent, quiet, nobody_idle };
    invite_result invite_helpers( spread_slot &, spread_slot const * p_enclosing, bool ticket_queued ) noexcept;

    // Tracked by the process-wide dispatch_tracking counter (in_flight_count()/
    // wait_until_idle()): used only by the fire_and_forget/dispatch path, whose
    // self_destructed_work wrapper pairs every increment here with an
    // in_flight_dec() once the (asynchronous, fire-and-move-on) work runs.
    void work_added          ( hardware_concurrency_t items = 1 ) noexcept;
    // Untracked: used by spread_the_sweat's dispatch paths, which have no
    // matching in_flight_dec() anywhere (spread_the_sweat is synchronous --
    // the caller is blocked until every iteration has run, so there is no
    // fire-and-move-on window for in_flight_count()/wait_until_idle() to
    // observe). What a spread may leave queued after it returns is the
    // ticket of its slot (see spread_with_helpers()): it is counted in
    // number_of_items() until a worker discards it (or uses it for the next
    // spread in the slot), and it runs none of the caller's work. Routing
    // spread through the tracked
    // work_added() above would increment the counter once per dispatched part
    // (or once per call, depending on the code path) with nothing to ever
    // decrement it back -- a permanent leak.
    void work_added_untracked( hardware_concurrency_t items = 1 ) noexcept;
    void work_completed(                                        ) noexcept;

private:
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    struct alignas( thrd_lite::destructive_interference_size ) worker_thread : thrd_lite::thread
    {
        using thrd_lite::thread::operator=;

        void notify() noexcept;

        bool enqueue(                     work_t &&                                         , my_queue & ) noexcept;
        bool enqueue( std::move_iterator< work_t * >, hardware_concurrency_t number_of_items, my_queue &, bool notify_worker = true ) noexcept;

        // event_ gets its own cache line: the worker side spins/waits on (and
        // CASes) its words while the producer side takes token_mutex_ and
        // manipulates token_ on every enqueue -- sharing a line makes every
        // producer token operation a coherence miss against the worker's spin
        // (measured on the fire path's flat profile).
        alignas( thrd_lite::destructive_interference_size ) thrd_lite::semaphore event_;
        // Set while the worker runs an item, which event_'s token count does
        // not show (see next_dispatch_target()). Shares event_'s line -
        // dispatch reads both together. (A bit of the idle set per item would
        // be a contended read-modify-write per item.)
        std::atomic<bool> executing_{ false };
        alignas( thrd_lite::destructive_interference_size ) thrd_lite::spin_lock token_mutex_; // producer tokens are not thread safe (support concurrent spread_the_sweat calls)
        std::optional<my_queue::producer_token_t>                                token_;
#   ifdef __linux__
        pid_t thread_id_ = 0;
#   endif // Linux
    }; // struct worker_thread

    // The worker that the next fire_and_forget item is queued on and signalled
    // to. Round-robin rather than always pool_.front(): each worker sleeps on
    // its OWN event and the work-stealing dequeue sits after that wait, so a
    // worker nobody signals never reaches it. Always targeting the first worker
    // therefore runs every dispatched item on that one thread with the rest of
    // the pool asleep - i.e. no concurrency at all on the fire-and-forget
    // dispatch path. For the same reason an item must never be left queued
    // only behind a worker that is busy running something else while other
    // workers sleep: enqueue_on() then wakes an idle one, which steals it (see
    // the idle set below). spread_the_sweat is unaffected: it hands its
    // invites to idle workers explicitly (see wake_idle()).
    worker_thread & next_dispatch_target() noexcept;
    bool            enqueue_fire        ( work_t && ) noexcept;
    bool            enqueue_on          ( worker_thread &, work_t && ) noexcept;

    // The idle set (see idle_group below for its layout): one bit per worker
    // that waits for work (spins or sleeps in its event, not claimed), clear
    // for the one that runs or looks for work, and from the moment someone
    // claimed (and so signalled) it until it wakes up. It is the one place
    // where producers learn who can be woken: a producer claims workers from
    // it (wake_idle()). A worker adds itself only when it is about to wait, so
    // the set is not touched while a worker has items to run. By the idle
    // pairing (see fence_after_rmw() in generic.cpp) either the worker sees a
    // queued item or its producer sees the worker (and claims and signals it).
    // A worker never sleeps (or exits) while the queue has items either, so an
    // item that a dequeue spuriously reports as missing (concurrent dequeues
    // in progress make the queue look empty for a moment) is still found.
    // What the set cannot say is that a worker that is not in it runs an
    // item: executing_ does (see enqueue_on()).
    void set_idle             ( hardware_concurrency_t worker_index ) noexcept; // followed by a fence
    void withdraw_idle        ( hardware_concurrency_t worker_index ) noexcept;
    bool claim_idle           ( hardware_concurrency_t worker_index ) noexcept; // if it is idle: claims it (the caller signals it)
    void propagate_spread_wake( hardware_concurrency_t worker_index ) noexcept;

    hardware_concurrency_t idle_workers() const noexcept; // how many are in the set (relaxed loads)
    bool                   pool_sleeps () const noexcept; // every worker is in the set and the first one sleeps (see invite_helpers())

#if defined( __ANDROID__ )
    // Partial fix attempt for slow thread synchronization on older Android
    // versions (it seems to be related to the OS version rather than the
    // kernel version).
    thrd_lite::semaphore work_semaphore_;
#endif // Android
#else // PSI_SWEATER_EXACT_WORKER_SELECTION
    using worker_thread = thrd_lite::thread;

    thrd_lite::semaphore work_semaphore_;
#endif // PSI_SWEATER_EXACT_WORKER_SELECTION

    // The item counter changes with every item that is queued or done, and
    // the rotor changes with fired items. They get a cache line of their own,
    // apart from the members that the workers and the spreads read all the
    // time and change seldom (the exit flag, the address of the idle set,
    // the size of the pool): otherwise every change of the counter would take
    // that line away from their readers (see docs/spread.md).
    alignas( thrd_lite::destructive_interference_size )
    std::atomic<hardware_concurrency_t> work_items_     = 0;
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    std::atomic<std::uint32_t         > dispatch_rotor_ = 0; // see next_dispatch_target()
#endif
    alignas( thrd_lite::destructive_interference_size )
    std::atomic<bool                  > brexit_         = false;
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    // The idle set: the workers are divided into groups, each in a word of
    // its own cache line, so that workers that run out of work at the same
    // time (the end of a spread) do not all update the same line.
    static constexpr hardware_concurrency_t idle_group{ 16 };
    struct alignas( thrd_lite::destructive_interference_size ) idle_word { std::atomic<std::uint64_t> bits{ 0 }; };
    std::unique_ptr<idle_word[]> idle_;
#endif

    /// \todo Further queue refinements.
    /// http://ithare.com/implementing-queues-for-event-driven-programs
    /// https://en.wikipedia.org/wiki/Work_stealing
    /// http://www.drdobbs.com/parallel/writing-lock-free-code-a-corrected-queue/210604448
    /// https://github.com/cameron314/readerwriterqueue
    /// http://moodycamel.com/blog/2013/a-fast-lock-free-queue-for-c++
    /// http://stackoverflow.com/questions/1164023/is-there-a-production-ready-lock-free-queue-or-hash-implementation-in-c#14936831
    /// https://github.com/facebook/folly/blob/master/folly/docs/ProducerConsumerQueue.md
    /// https://github.com/facebook/folly/blob/master/folly/MPMCQueue.h
    /// http://landenlabs.com/code/ring/ring.html
    /// https://github.com/Qarterd/Honeycomb/blob/master/src/common/Honey/Thread/Pool.cpp
    ///                                       (12.10.2016.) (Domagoj Saric)
    my_queue queue_;

    // The slots through which the workers reach the spreads (see spread_slot
    // in generic.cpp): allocated with the pool, so they outlive every queue
    // entry that names one (the pool drains its queue before it frees them).
    std::unique_ptr<spread_slot[]> slots_;
    std::uint32_t                  slot_count_{ 0 };
    // For the last-resort drain of the queue (see stop_and_destroy_pool()).
    my_queue::consumer_token_t consumer_token_;

#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
#   ifdef __ANDROID__
#       define NUM_THREAD_CORRECTIONS 0
#   else
#       define NUM_THREAD_CORRECTIONS PSI_SWEATER_USE_CALLER_THREAD
#   endif
    using pool_threads_t = psi::vm::fc_vector<worker_thread, PSI_SWEATER_MAX_HARDWARE_CONCURRENCY - NUM_THREAD_CORRECTIONS>;
#   undef NUM_THREAD_CORRECTIONS
#else
    using pool_threads_t = std::span<worker_thread>;
#endif
    pool_threads_t pool_;
}; // class shop

namespace events
{
    /// Invoked once on each pool worker thread, on that thread, just before it
    /// begins processing work. A weak no-op by default (defined in generic.cpp,
    /// like the instrumentation hooks alongside it); a consumer may override it
    /// with a strong definition to perform per-thread initialisation the pool
    /// is unaware of — e.g. mimalloc's mi_thread_init() so a worker whose first
    /// allocation is an in-place realloc does not dereference a not-yet-
    /// initialised (NULL) thread heap.
    void worker_thread_init( hardware_concurrency_t worker_index ) noexcept;
} // namespace events

//------------------------------------------------------------------------------
} // namespace psi::sweater::generic
//------------------------------------------------------------------------------
