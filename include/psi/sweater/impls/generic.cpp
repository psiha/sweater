////////////////////////////////////////////////////////////////////////////////
///
/// \file generic.cpp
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
#include "generic.hpp"
#include <psi/build/attributes.hpp>
#include <psi/build/disable_warnings.hpp>
#include "../dispatch_tracking.hpp"

#include <algorithm>
#include <bit>
#include <new>
#include <thread>
//------------------------------------------------------------------------------
#if PSI_SWEATER_EXACT_WORKER_SELECTION && defined( _WIN32 ) && !defined( _WIN64 )
struct _IMAGE_DOS_HEADER;
extern "C" _IMAGE_DOS_HEADER __ImageBase;
#endif
//------------------------------------------------------------------------------
namespace psi::sweater::generic
{
//------------------------------------------------------------------------------

#ifdef __clang__
// Clang does not support [[ (un)likely ]] cpp attributes
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-attributes"
#endif // clang

namespace events
{
#if defined( __GNUC__ )
#   define WEAK __attribute__(( weak ))
#else
#   define WEAK
#endif

    WEAK void caller_stalled           ( std::uint8_t /*current_work_stealing_division*/                                                   ) noexcept {}
    WEAK void caller_join_begin        ( bool /*spinning*/                                                                                 ) noexcept {}
    WEAK void caller_join_end          (                                                                                                   ) noexcept {}
    WEAK void caller_work_begin        (                                          std::uint32_t /*iterations*/                             ) noexcept {}
    WEAK void caller_work_end          (                                                                                                   ) noexcept {}
    WEAK void caller_stolen_work_begin (                                                                                                   ) noexcept {}
    WEAK void caller_stolen_work_end   ( std::uint32_t          /*stolen_items*/                                                           ) noexcept {}
    WEAK void worker_enqueue_begin     ( hardware_concurrency_t /*worker_index*/, std::uint32_t /*begin_iter*/, std::uint32_t /*end_iter*/ ) noexcept {}
    WEAK void worker_enqueue_end       ( hardware_concurrency_t /*worker_index*/                                                           ) noexcept {}
    WEAK void worker_work_begin        ( hardware_concurrency_t /*worker_index*/                                                           ) noexcept {}
    WEAK void worker_work_end          ( hardware_concurrency_t /*worker_index*/                                                           ) noexcept {}
    WEAK void worker_sleep_begin       ( hardware_concurrency_t /*worker_index*/                                                           ) noexcept {}
    WEAK void worker_sleep_end         ( hardware_concurrency_t /*worker_index*/                                                           ) noexcept {}
    WEAK void worker_bulk_enqueue_begin( hardware_concurrency_t /*number_of_workers*/                                                      ) noexcept {}
    WEAK void worker_bulk_enqueue_end  (                                                                                                   ) noexcept {}
    WEAK void worker_bulk_signal_begin ( hardware_concurrency_t /*number_of_workers*/                                                      ) noexcept {}
    WEAK void worker_bulk_signal_end   (                                                                                                   ) noexcept {}

    WEAK void spread_begin             ( std::uint32_t /*iterations*/                                                                      ) noexcept {}
    WEAK void spread_preexisting_work  (                                          hardware_concurrency_t /*items_in_shop*/                 ) noexcept {}
    WEAK void spread_recursive_call    ( hardware_concurrency_t /*worker_index*/, hardware_concurrency_t /*items_in_shop*/                 ) noexcept {}
    WEAK void spread_end               ( hardware_concurrency_t /*dispatched_parts*/, bool /*caller_used*/                                 ) noexcept {}

    WEAK void worker_thread_init       ( hardware_concurrency_t /*worker_index*/                                                           ) noexcept {}

#undef WEAK
} // namespace events

namespace
{
    // The pool the current thread is a worker of, and which of its workers it
    // is. Asking the shop's item counter instead whether a spread is a
    // recursive one does not work: an item is counted only after it was
    // queued, so it can already be running (and spreading) while the shop
    // still looks empty.
    constinit thread_local shop const *           this_threads_shop  { nullptr };
    constinit thread_local hardware_concurrency_t this_threads_worker{ 0       };

    // Out of line: called once per worker thread, and kept out of the code
    // generated for the worker loop.
    BOOST_NOINLINE
    void this_thread_is_worker( shop const & parent, hardware_concurrency_t const worker_index ) noexcept
    {
        this_threads_shop   = &parent;
        this_threads_worker = worker_index;
    }
} // anonymous namespace

#if PSI_SWEATER_HMP
bool shop::hmp = true;
shop::hmp_config shop::hmp_clusters;
#endif

#if PSI_SWEATER_SPIN_BEFORE_SUSPENSION
#ifdef __ANDROID__
// The historical Android value, tuned against that platform's slow thread
// signals -- deliberately untouched by the general-default change below
// (no Android hardware in the bench fleet to re-tune it on).
std::uint32_t shop::worker_spin_count{ 100 * 1000 };
#else
// Small on purpose -- see generic_config.hpp's spin-before-suspension note:
// ~1k nops captures the catch-the-next-dispatch win (fire flat-to-better,
// back-to-back small-spread join ~30-40% faster on Apple Silicon) while
// large counts regress both by oversubscribing the cores after a join.
std::uint32_t shop::worker_spin_count{ 1000 };
#endif // Android
#if PSI_SWEATER_USE_CALLER_THREAD
std::uint32_t shop::caller_spin_count{ 100 * 1000 };
#endif // PSI_SWEATER_USE_CALLER_THREAD
#endif // PSI_SWEATER_SPIN_BEFORE_SUSPENSION

// Store-load (Dekker) pairings: two threads each publish their own atomic,
// fence, then read the other's
//     A: publish x; fence; read y        B: publish y; fence; read x
// and the outcome to rule out is that both reads miss the other side's
// publication. A seq_cst fence on each side rules it out: the side whose fence
// comes later in the single total order of seq_cst operations reads the
// other's publication (or a later value). Without the fences it is allowed
// even when the publication is a seq_cst read-modify-write, as the read after
// it is relaxed and so not part of that order: an ARMv8.0 exclusive pair
// (ldaxr/stlxr), for one, lets a later plain load be satisfied before its
// store is visible to other cores. On x86 every read-modify-write is a locked
// instruction, which no later load passes, so there only the compiler has to
// be kept from moving the load up (a property of the x86 mapping, not one the
// C++ model promises), which is why run() sets executing_ with an exchange,
// not a store.
//
// - The busy pairing: enqueue_on() signals the target (a fetch_add on its
//   event_ count), fences, reads its executing_; the worker loop's run() sets
//   executing_ (an exchange), fences, reads its event_ count (try_wait()).
//   Ruled out: the enqueuer sees the worker not running an item and the
//   worker sees no token, leaving the item queued behind the running one with
//   no other worker woken. Whichever side sees the other wakes an idle worker
//   to steal the item (both may, then one is woken for nothing).
// - The idle pairing: a producer queues the item, fences (in wake_idle()),
//   reads the idle set; a worker sets its bit in the set (set_idle(), a
//   fetch_or), fences, reads the queue (empty()). Ruled out: the producer sees
//   no idle worker and the worker sees an empty queue, so the worker sleeps
//   while the item waits with nobody signalled. The producer side fences on
//   every architecture: the queue publishes an item with a release store, not
//   a read-modify-write.
#if PSI_SWEATER_EXACT_WORKER_SELECTION
static void fence_after_rmw() noexcept
{
#if defined( __x86_64__ ) || defined( __i386__ ) || defined( _M_X64 ) || defined( _M_IX86 )
    std::atomic_signal_fence( std::memory_order_seq_cst );
#else
    std::atomic_thread_fence( std::memory_order_seq_cst );
#endif
}
#endif // PSI_SWEATER_EXACT_WORKER_SELECTION

auto shop::worker_loop( [[ maybe_unused ]] hardware_concurrency_t const worker_index ) noexcept
{
    /// \note PSI_SWEATER_EXACT_WORKER_SELECTION requires the worker
    /// index to be captured by the worker lambda - this makes it larger
    /// than a void pointer and thus requries the 'synchronized_invocation'
    /// path in the create thread call. This in turn causes deadlocks when
    /// shops are created as global variables under
    /// - Windows in DLLs (as the DLL entry procedure then blocks when it
    ///   must not do so). As a workaround the worker index and the shop
    ///   instance pointer are packed together (expecting to never be
    ///   further apart than 2GB, avoiding the 64bit address canonical
    ///   form pointer tagging complexities)
    /// - Emscripten because threads are not created until control is
    ///   yielded back to JS code (and sweat_shop constructor dead locks
    ///   waiting for the workers to start - as control is never returned
    ///   JS).
    /// https://lwn.net/Articles/718888
    /// https://source.android.com/devices/tech/debug/tagged-pointers
    ///                                   (13.08.2020.) (Domagoj Saric)
#if PSI_SWEATER_EXACT_WORKER_SELECTION && ( defined( _WIN64 ) || defined( __LP64__ ) )
    static_assert( sizeof( void * ) == 8 );
    static std::byte /*const - MSVC '& on constant'!?*/ dummy_reference_object{};
    auto const shop_offset{ reinterpret_cast<std::byte const *>( this ) - &dummy_reference_object };
    struct shop_and_worker_t
    {
        std:: int64_t shop_offset  : 48;
        std::uint64_t worker_index : 16;
    } const shop_and_worker{ .shop_offset = shop_offset, .worker_index = worker_index };
    static_assert( sizeof( void * ) == sizeof( shop_and_worker ) );
    BOOST_ASSERT( shop_and_worker.shop_offset  == shop_offset  );
    BOOST_ASSERT( shop_and_worker.worker_index == worker_index );
#elif PSI_SWEATER_EXACT_WORKER_SELECTION
    static_assert( sizeof( void * ) == 4 );
#   ifdef _WIN32
    using global_offset_t = std::uint32_t;
    static std::byte const & dummy_reference_object{ reinterpret_cast<std::byte const &>( __ImageBase ) };
#   else
    using global_offset_t = std::int32_t;
    static std::byte const dummy_reference_object{};
#   endif
    auto const shop_offset{ static_cast<global_offset_t>( reinterpret_cast<std::byte const *>( this ) - &dummy_reference_object ) };
    struct shop_and_worker_t
    {
        global_offset_t shop_offset  : 27;
        std::uint32_t   worker_index :  5;
    } const shop_and_worker{ .shop_offset = shop_offset, .worker_index = worker_index };
    static_assert( sizeof( void * ) == sizeof( shop_and_worker ) );
    BOOST_ASSERT( shop_and_worker.shop_offset  == shop_offset  );
    BOOST_ASSERT( shop_and_worker.worker_index == worker_index );
#else
    auto const p_shop{ this };
#endif // EWS
    auto worker_loop_impl
    {
        [=]() noexcept
        {
#       if PSI_SWEATER_EXACT_WORKER_SELECTION
            auto & parent{ const_cast< shop & >( *reinterpret_cast<shop const *>( &dummy_reference_object + shop_and_worker.shop_offset ) ) };
            auto const worker_index{ static_cast<hardware_concurrency_t>( shop_and_worker.worker_index ) };
#       else
            auto & parent{ *p_shop };
            auto const worker_index{ static_cast<hardware_concurrency_t>( -1 ) };
#       endif // PSI_SWEATER_EXACT_WORKER_SELECTION

#       if PSI_SWEATER_EXACT_WORKER_SELECTION
#           ifdef __linux__
            parent.pool_[ worker_index ].thread_id_ = ::gettid();
#           endif // linux
            auto       & __restrict producer_token{                                   parent.pool_[ worker_index ].token_                          };
#           ifdef __ANDROID__
            auto       & __restrict work_event    { !thrd_lite::slow_thread_signals ? parent.pool_[ worker_index ].event_ : parent.work_semaphore_ };
#           else
            auto       & __restrict work_event    {                                   parent.pool_[ worker_index ].event_                          };
#           endif // Android
#       else // PSI_SWEATER_EXACT_WORKER_SELECTION
            auto       & __restrict work_event    { parent.work_semaphore_ };
#       endif // PSI_SWEATER_EXACT_WORKER_SELECTION
            auto       & __restrict queue         { parent.queue_  };
            auto const & __restrict exit          { parent.brexit_ };

            auto consumer_token{ queue.consumer_token() };

            work_t work;

            auto const run
            {
                [ & ]() noexcept
                {
#               if PSI_SWEATER_EXACT_WORKER_SELECTION
                    // Work queued on this worker since it last looked waits
                    // behind the item about to run, possibly for long. The
                    // worker half of the busy pairing (see fence_after_rmw();
                    // its partner is enqueue_on()): set executing_, fence,
                    // take a token from event_; if it gets one, it wakes an
                    // idle worker to steal (who finds nothing if that token's
                    // item was already taken, by a thief or by this worker).
                    auto & self{ parent.pool_[ worker_index ] };
                    if ( !thrd_lite::slow_thread_signals )
                    {
                        self.executing_.exchange( true, std::memory_order_seq_cst );
                        fence_after_rmw();
                        if ( work_event.try_wait() ) [[ unlikely ]]
                            parent.wake_idle( 1, worker_index );
                    }
#               endif // EWS
                    events::worker_work_begin( worker_index );
                    work();
                    parent.work_completed();
                    events::worker_work_end  ( worker_index );
#               if PSI_SWEATER_EXACT_WORKER_SELECTION
                    // Relaxed, no fence: an enqueuer that still reads true
                    // only wakes an idle worker for nothing; one that reads
                    // false has signalled this worker, which no longer runs
                    // an item and takes the token (or the item) before it
                    // waits.
                    self.executing_.store( false, std::memory_order_relaxed );
#               endif // EWS
                }
            };

            // One-shot per-worker init hook (weak no-op unless a consumer
            // overrides it — e.g. rama installs mimalloc's mi_thread_init).
            events::worker_thread_init( worker_index );

            this_thread_is_worker( parent, worker_index );

            for ( ; ; )
            {
#           if PSI_SWEATER_EXACT_WORKER_SELECTION
                while
                (
                    !thrd_lite::slow_thread_signals &&
                    PSI_LIKELY( queue.dequeue_from_producer( work, *producer_token ) )
                ) [[ likely ]]
                {
                    run();
                }
#           endif // EWS
                // Work stealing for EWS
                while ( queue.dequeue( work, consumer_token ) ) [[ likely ]]
                {
                    run();
                }

#           if PSI_SWEATER_EXACT_WORKER_SELECTION
                // A signal that is already waiting is a look at the queue that
                // somebody asked for: take it and look, without anything
                // else (the common case of a stream of items, each of which
                // signals).
                if ( !thrd_lite::slow_thread_signals && work_event.try_wait() )
                    continue;
#           endif // EWS
                if ( PSI_UNLIKELY( exit.load( std::memory_order_relaxed ) ) )
                    return;
                // Neither sleep past an item that is still queued: the
                // dequeues above can miss one that concurrent dequeues are in
                // the middle of taking (they only look empty), and every
                // producer has signalled someone else. Hence the worker half
                // of the idle pairing (see fence_after_rmw(); its partner is
                // wake_idle()): set the idle bit, fence, look at the queue
                // once more.
#           if PSI_SWEATER_EXACT_WORKER_SELECTION
                if ( !thrd_lite::slow_thread_signals )
                {
                    parent.set_idle( worker_index );
                    if ( !queue.empty() ) [[ unlikely ]]
                    {
                        parent.withdraw_idle( worker_index );
                        std::this_thread::yield();
                        continue;
                    }
                }
                else
#           endif // EWS
                if ( !queue.empty() ) [[ unlikely ]]
                {
                    std::this_thread::yield();
                    continue;
                }
                events::worker_sleep_begin( worker_index );
#           if PSI_SWEATER_SPIN_BEFORE_SUSPENSION
                work_event.wait( worker_spin_count );
#           else
                work_event.wait();
#           endif // PSI_SWEATER_SPIN_BEFORE_SUSPENSION
                events::worker_sleep_end  ( worker_index );
#           if PSI_SWEATER_EXACT_WORKER_SELECTION
                // Woken (by a claim, which cleared the bit, or by a signal sent
                // to this worker in particular, which did not).
                if ( !thrd_lite::slow_thread_signals )
                {
                    parent.withdraw_idle( worker_index );
                    // Freshly woken with work still in flight: continue the
                    // spread wake tree (see propagate_spread_wake) before
                    // starting to consume. Keyed off the shop-wide item
                    // counter, which can be ahead of what the queue shows
                    // (moodycamel consumers can observe a spuriously empty
                    // queue while items exist). A false positive (items that
                    // are merely executing) costs a look at two idle bits.
                    if ( parent.number_of_items() != 0 )
                        parent.propagate_spread_wake( worker_index );
                }
#           endif // EWS
            }
        }
    }; // worker_loop_impl
#if defined( _WIN32 ) || defined( __EMSCRIPTEN__ )
    static_assert
    (
        thrd_lite::detail::fits_into_a_pointer< decltype( worker_loop_impl ) >,
        "This worker_loop_impl will cause a dead lock in the constructor of global shops inside DLLs under Windows or under Emscripten"
    );
#endif // Windows || Emscripten
    return worker_loop_impl;
}

auto shop::number_of_worker_threads() const noexcept
{
    auto const worker_threads{ static_cast<hardware_concurrency_t>( pool_.size() ) };
#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
    BOOST_ASSUME( worker_threads <= PSI_SWEATER_MAX_HARDWARE_CONCURRENCY );
#endif
    return worker_threads;
}

shop::shop()
    :
    consumer_token_{ queue_.consumer_token() }
{
#ifdef __GNUC__ // compilers with init_priority attribute (see hardware_concurency.hpp)
    hardware_concurrency_t local_hardware_concurrency( thrd_lite::hardware_concurrency_max );
#else
    /// \note Avoid the static-initialization-order-fiasco (for compilers
    /// not supporting the init_priority attribute) by not using the
    /// global hardware_concurrency_max variable (i.e. allow users to
    /// safely create plain global-variable sweat_shop singletons).
    ///                                   (01.05.2017.) (Domagoj Saric)
    hardware_concurrency_t local_hardware_concurrency( thrd_lite::get_hardware_concurrency_max() );
#endif // __GNUC__
#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
    /// \note Fail-safe for possible future devices that may overflow
    /// PSI_SWEATER_MAX_HARDWARE_CONCURRENCY or for cases like running an
    /// ARMv7 slice on modern ARMv8 hardware.
    ///                                   (14.12.2021.) (Domagoj Saric)
    local_hardware_concurrency = std::min<hardware_concurrency_t>( local_hardware_concurrency, PSI_SWEATER_MAX_HARDWARE_CONCURRENCY );
#endif
    BOOST_ASSUME( local_hardware_concurrency > 0 );
    create_pool( local_hardware_concurrency - PSI_SWEATER_USE_CALLER_THREAD );
}

shop::~shop() noexcept { stop_and_destroy_pool(); }

hardware_concurrency_t shop::number_of_workers() const noexcept
{
    auto const actual_number_of_workers{ number_of_worker_threads() + PSI_SWEATER_USE_CALLER_THREAD };
#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
    BOOST_ASSUME( actual_number_of_workers <= PSI_SWEATER_MAX_HARDWARE_CONCURRENCY );
#endif
    return static_cast<hardware_concurrency_t>( actual_number_of_workers );
}

// https://web.archive.org/web/20161026022836/http://www.route32.net/2016/09/ticks-scheduling-and-confighz-overview.html
// https://unix.stackexchange.com/questions/466722/how-to-change-the-length-of-time-slices-used-by-the-linux-cpu-scheduler

[[gnu::optimize("Os")]]
bool shop::set_priority( thrd_lite::priority const new_priority ) noexcept
{
#ifdef __EMSCRIPTEN__
    return new_priority == thrd_lite::priority::normal;
#else // !Emscripten
    [[ maybe_unused ]] auto const nice_value( static_cast<int>( new_priority ) );
    bool success( true );
    for ( auto & thread : pool_ )
    {
        success &= thread.set_priority( new_priority );
    }

#if defined( __linux ) // also on Android
    if ( !success )
    {
#   if PSI_SWEATER_HMP // Disable HMP to get all workers queried
        auto hmp_setting{ hmp };
        hmp = false;
#   endif // PSI_SWEATER_HMP
#   if PSI_SWEATER_USE_CALLER_THREAD
        auto const caller_id{ ::gettid() };
#   endif // PSI_SWEATER_USE_CALLER_THREAD
        success = true;
        spread_the_sweat
        (
            thrd_lite::hardware_concurrency_max,
            [ =, &success ]( iterations_t, iterations_t /*worker index?*/ ) noexcept
            {
#           if PSI_SWEATER_USE_CALLER_THREAD
                /// \note Do not change the caller thread's priority.
                ///                       (05.05.2017.) (Domagoj Saric)
                if ( ::gettid() != caller_id )
#           endif // PSI_SWEATER_USE_CALLER_THREAD
                {
                    auto const result( ::setpriority( PRIO_PROCESS, 0, nice_value ) );
                    BOOST_ASSERT( ( result == 0 ) || ( errno == EACCES ) );
                    success &= ( result == 0 );
                }
            }
        );
#   if PSI_SWEATER_HMP
        hmp = hmp_setting;
#   endif // PSI_SWEATER_HMP
    }
#endif // __linux
    return success;
#endif // !Emscripten
}

PSI_COLD
bool shop::bind_worker
(
    hardware_concurrency_t const worker_index,
    cpu_affinity_mask      const mask
) noexcept
{
    if ( worker_index >= number_of_worker_threads() ) // e.g. an empty pool (a parallelism of one)
        return false;
    auto & thread{ pool_[ worker_index ] };
    auto succeeded{ thread.bind_to_cpu( mask ) };
    if ( !succeeded )
    {
#   if defined( __linux__ )
#       if PSI_SWEATER_EXACT_WORKER_SELECTION
        succeeded |= thrd_lite::thread::bind_to_cpu( thread.thread_id_, mask );
#       else
#       if PSI_SWEATER_HMP // Disable HMP to get all workers queried
        auto hmp_setting{ hmp };
        hmp = false;
#       endif // PSI_SWEATER_HMP
        int result{ 2 };
        spread_the_sweat
        (
            number_of_worker_threads(),
            [ &, target_handle = thread.get_id() ]( iterations_t, iterations_t ) noexcept
            {
                auto const current{ pthread_self() };
                if ( current == target_handle )
                {
                    BOOST_ASSERT( result == 2 );
                    result = thread.bind_to_cpu( ::gettid(), mask );
                    BOOST_ASSERT( result != 2 );
                }
            }
        );
#       if PSI_SWEATER_HMP
        hmp = hmp_setting;
#       endif // PSI_SWEATER_HMP
        BOOST_ASSERT( result != 2 );
        succeeded |= ( result == 1 ); // the bool of thread::bind_to_cpu()
#       endif // EWS or spread version
#   endif // Linux
    }
    return succeeded;
}

bool shop::bind_worker_to_cpu( hardware_concurrency_t const worker_index, unsigned const cpu_id ) noexcept
{
#ifdef __EMSCRIPTEN__
    (void)worker_index; (void)cpu_id;
    return false;
#else
    cpu_affinity_mask mask;
    mask.add_cpu( cpu_id );
    return bind_worker( worker_index, mask );
#endif
}

PSI_COLD
void shop::set_max_allowed_threads( hardware_concurrency_t const max_threads )
{
    // Invitations to a spread that has already completed may still be queued
    // (see spread_with_helpers()): the workers discard them as they stop.
    BOOST_ASSERT_MSG( queue_.empty() || ( number_of_items() <= queued_helpers_.load( std::memory_order_relaxed ) ), "Cannot change parallelism level while items are in queue." );
    BOOST_ASSERT_MSG( !hmp          , "Cannot change number of workers directly when HMP is enabled" );
    stop_and_destroy_pool();
    create_pool( max_threads - PSI_SWEATER_USE_CALLER_THREAD );
}

hardware_concurrency_t shop::number_of_items() const noexcept
{
#if 0
    return queue_.depth();
#else
    return work_items_.load( std::memory_order_acquire );
#endif
}

#if PSI_SWEATER_HMP
PSI_COLD
void shop::configure_hmp( hmp_clusters_info const config, std::uint8_t const number_of_clusters )
{
    BOOST_ASSERT( number_of_clusters <= config.max_clusters );
    hmp_clusters.number_of_clusters = number_of_clusters;

    hardware_concurrency_t number_of_cores{ 0 };

    float cluster_capacities[ config.max_clusters ];
    float total_power{ 0 };
    for ( auto cluster{ 0 }; cluster < number_of_clusters; ++cluster )
    {
        hmp_clusters.cores[ cluster ] = config.cores[ cluster ];
        cluster_capacities[ cluster ] = config.power[ cluster ];
        number_of_cores += hmp_clusters.cores[ cluster ];
        total_power     += cluster_capacities[ cluster ];
    }

    std::uint8_t final_total_power{ 0 };
    for ( auto cluster{ 0 }; cluster < number_of_clusters; ++cluster )
    {
        hmp_clusters.power[ cluster ] = static_cast<std::uint8_t>( cluster_capacities[ cluster ] / total_power * hmp_config::max_power );
        final_total_power += hmp_clusters.power[ cluster ];
    }
    BOOST_ASSERT // max integer rounding error
    (
        final_total_power >= ( hmp_config::max_power - ( number_of_clusters - 1 ) ) &&
        final_total_power <= ( hmp_config::max_power + ( number_of_clusters - 1 ) )
    );
    auto const  overflow_err{ static_cast<std::uint8_t>( std::max( 0, final_total_power     - hmp_config::max_power ) ) };
    auto const underflow_err{ static_cast<std::uint8_t>( std::max( 0, hmp_config::max_power - final_total_power     ) ) };
    hmp_clusters.power[ number_of_clusters - 1 ] -=  overflow_err;
    hmp_clusters.power[ 0                      ] += underflow_err;

    final_total_power -=  overflow_err;
    final_total_power += underflow_err;
    BOOST_ASSERT( final_total_power == hmp_config::max_power );

    hmp = !thrd_lite::slow_thread_signals;

    create_pool( number_of_cores - PSI_SWEATER_USE_CALLER_THREAD );
}
#endif // PSI_SWEATER_HMP

PSI_COLD
void shop::create_pool( hardware_concurrency_t const size )
{
    BOOST_ASSERT_MSG( size <= thrd_lite::get_hardware_concurrency_max(), "Requested parallelism level not offered in hardware." );
    auto const current_size( pool_.size() );
    if ( size == current_size )
        return;
    stop_and_destroy_pool();
    brexit_.store( false, std::memory_order_relaxed );
#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
    pool_.resize( size );
#else
    auto p_workers( std::make_unique<worker_thread[]>( size ) );
    pool_ = { p_workers.get(), size };
#endif // !PSI_SWEATER_MAX_HARDWARE_CONCURRENCY

#   if PSI_SWEATER_EXACT_WORKER_SELECTION
    idle_ = std::make_unique<idle_word[]>( ( size + idle_group - 1U ) / idle_group ); // zeroed: workers set their own bits
#   endif // EWS
    for ( hardware_concurrency_t worker_index{ 0 }; worker_index < size; ++worker_index )
    {
#   if PSI_SWEATER_EXACT_WORKER_SELECTION
        if ( !thrd_lite::slow_thread_signals )
            pool_[ worker_index ].token_.emplace( queue_.producer_token() );
#   endif // PSI_SWEATER_EXACT_WORKER_SELECTION
        pool_[ worker_index ] = worker_loop( worker_index );
    }
#if !PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
    p_workers.release();
#endif // !PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
    std::atomic_thread_fence( std::memory_order_seq_cst );
}


PSI_COLD
void shop::stop_and_destroy_pool() noexcept
{
    brexit_.store( true, std::memory_order_relaxed );
    wake_all_workers();
    for ( auto & worker : pool_ )
        worker.join();
    // Whatever the workers left queued (they do not stop before the queue is
    // empty, this is the backstop) is run here: in particular, the
    // invitations to a spread hold a reference to it.
    {
        work_t work;
        while ( queue_.dequeue( work, consumer_token_ ) )
        {
            work();
            work_completed();
        }
    }
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    idle_.reset();
#endif
#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
    pool_.clear();
#else
    delete[] pool_.data();
    pool_ = {};
#endif // PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
}

BOOST_NOINLINE
void shop::perform_caller_work
(
    iterations_t                   const iterations,
    spread_work_template_t const &       work_part_template,
    thrd_lite::barrier           &       completion_barrier
) noexcept
{
    events::caller_work_begin( iterations );
    work_t caller_chunk{ work_part_template };
    auto & chunk_setup{ caller_chunk.target_as<spread_work_base>() };
    chunk_setup.start_iteration = 0;
    chunk_setup.  end_iteration = iterations;
    BOOST_ASSERT( chunk_setup.p_completion_barrier == &completion_barrier );
    completion_barrier.add_expected_arrival();
    work_added_untracked();
    caller_chunk        ();
    work_completed      ();
    events::caller_work_end();
}

// Inter-spread work stealing (as another dynamic way of handling heterogenous
// CPU configurations, unbalanced loads by other/background processes,
// inconsistent/slow/unpredictable behaviour of OS thread signaling and
// managment primitevs) is implemented by splitting/dividing per-core work
// chunks/items or, IOW, producing more smaller/shorter work items.
// This incurrs an overhead (produces more queue traffic) which is negligible
// compared to practical runtime speedups and it (the queue based approach) is
// required for a dispatcher which supports concurrent and recursive dispatches.
std::uint8_t const spread_work_stealing_division_min{  4 };
std::uint8_t const spread_work_stealing_division_max{ 16 }; // has to be limited (among other reasons) not to overflow hardware_concurrency_t
std::atomic<std::uint8_t> shop::spread_work_stealing_division{ spread_work_stealing_division_min };

#if PSI_SWEATER_EXACT_WORKER_SELECTION
auto shop::dispatch_workers
(
    hardware_concurrency_t               worker_index,
    iterations_t                         iteration,
    hardware_concurrency_t         const max_parts,
    iterations_t                   const iterations_per_part,
    iterations_t                   const parts_with_extra_iteration,
    iterations_t                   const iterations, // total/max for the whole spread (not necessarily all for this call)
    thrd_lite::barrier           &       completion_barrier,
    spread_work_template_t const &       work_part_template
) noexcept
{
    auto const stealing_division{ spread_work_stealing_division.load( std::memory_order_relaxed ) };
    BOOST_ASSUME( stealing_division >= spread_work_stealing_division_min );
    BOOST_ASSUME( stealing_division <= spread_work_stealing_division_max );
    auto const slice_div
    {
        static_cast<std::uint8_t>
        (
            std::min<iterations_t>( stealing_division, std::max<iterations_t>( iterations_per_part, 1 ) ) // handle zero iterations_per_part
        )
    };
#ifdef BOOST_MSVC
    auto const slices{ static_cast<work_t *>( alloca( slice_div * sizeof( work_t ) ) ) };
#else
    alignas( work_t ) char slices_storage[ slice_div * sizeof( work_t ) ];
    auto const slices{ reinterpret_cast<work_t *>( slices_storage ) };
#endif // BOOST_MSVC

    for ( auto work_part{ 0U }; work_part < max_parts && iteration != iterations; ++work_part )
    {
        auto const start_iteration{ iteration };
        auto const extra_iteration{ work_part < parts_with_extra_iteration };
        auto const   end_iteration{ static_cast<iterations_t>( start_iteration + iterations_per_part + extra_iteration ) };
        events::worker_enqueue_begin( worker_index, start_iteration, end_iteration );
        auto const slice_iter            { ( iterations_per_part + extra_iteration ) / slice_div };
        auto       first_slice_extra_iter{ ( iterations_per_part + extra_iteration ) % slice_div };
        hardware_concurrency_t number_of_slices{ 0 };
        for ( auto iter{ start_iteration }; iter < end_iteration; )
        {
            BOOST_ASSUME( number_of_slices < slice_div );
            auto & work_chunk { *new ( &slices[ number_of_slices++ ] ) work_t{ work_part_template } };
            auto & chunk_setup{ work_chunk.target_as<spread_work_base>() };
            chunk_setup.start_iteration = iter;
            chunk_setup.  end_iteration = iter + first_slice_extra_iter + slice_iter;
            BOOST_ASSERT( chunk_setup.p_completion_barrier == &completion_barrier );
            BOOST_ASSERT( chunk_setup.start_iteration < chunk_setup.end_iteration );
            first_slice_extra_iter = 0;
            iter                   = chunk_setup.end_iteration;
            // Have to do incremental/'dynamic' 'number of work parts' counting
            // as the rounding and load balancing logic can produce a smaller
            // number than the simple number_of_work_parts calculation in the
            // non-HMP case.
            completion_barrier.add_expected_arrival();
            work_added_untracked();
        }
        BOOST_ASSERT( number_of_slices );
        // Wake only the FIRST worker of this dispatch run (the wake-tree root);
        // the rest are woken by the workers themselves (the worker loop) --
        // off the caller's critical path.
        BOOST_VERIFY( pool_[ worker_index ].enqueue( std::make_move_iterator( slices ), number_of_slices, queue_, /*notify:*/ work_part == 0 ) ); //...mrmlj...todo err handling
        iteration = end_iteration;
        events::worker_enqueue_end( worker_index );
        ++worker_index;
        for ( auto slice{ 0 }; slice < number_of_slices; ++slice )
        {
            slices[ slice ].~work_t();
        }
    }

    return std::make_pair( worker_index, iteration );
}
#endif // PSI_SWEATER_EXACT_WORKER_SELECTION

BOOST_NOINLINE
bool shop::spread_work
(
    spread_work_template_t       work_part_template,
    iterations_t           const iterations,
    iterations_t                 parallelizable_iterations_count
) noexcept
{
    if ( PSI_UNLIKELY( iterations == 0 ) ) [[ unlikely ]]
        return true;

    events::spread_begin( iterations );

    thrd_lite::barrier completion_barrier;
    work_part_template.target_as<spread_work_base>().p_completion_barrier = &completion_barrier;

    // Recursive spread_the_sweat calls: the calling worker cannot wait for
    // parts queued behind the very item it is running.
    if ( PSI_UNLIKELY( this_threads_shop == this ) ) [[ unlikely ]]
    {
        events::spread_recursive_call( this_threads_worker, number_of_items() );
        return spread_with_helpers( work_part_template, iterations, parallelizable_iterations_count, completion_barrier, true );
    }

    auto const items_in_shop{ number_of_items() };
    if ( PSI_UNLIKELY( items_in_shop ) ) [[ unlikely ]]
    {
        events::spread_preexisting_work( items_in_shop );

        // Support single-core Docker images (for other platforms assume no
        // single core systems actually exist nowadays) - in case of
        // concurrent spreads, err on the side of simplicity and perform
        // the work immediately on the caller (overcommiting the single
        // core).
#   if PSI_SWEATER_USE_CALLER_THREAD && defined( __linux__ ) && !defined( __ANDROID__ )
        if ( number_of_worker_threads() == 0 ) [[ unlikely ]]
        {
            perform_caller_work( iterations, work_part_template, completion_barrier );
            return true;
        }
#   endif // single CPU Docker

#   if PSI_SWEATER_USE_CALLER_THREAD
        // Every worker is taken: rather than queue everything and wait for the
        // work already in the shop, the caller starts on its own iterations
        // and the workers join in as they become free.
        if ( items_in_shop >= number_of_workers() )
        {
            return spread_with_helpers( work_part_template, iterations, parallelizable_iterations_count, completion_barrier, false );
        }
#   endif // PSI_SWEATER_USE_CALLER_THREAD
    }

#if !PSI_SWEATER_USE_PARALLELIZATION_COST
    parallelizable_iterations_count = 1;
#endif // PSI_SWEATER_USE_PARALLELIZATION_COST

    auto const actual_number_of_workers{ number_of_workers() };
    auto const free_workers            { static_cast<hardware_concurrency_t>( std::max<int>( 0, actual_number_of_workers - items_in_shop ) ) };
    auto const max_work_parts          { free_workers ? free_workers : number_of_worker_threads() }; // prefer using any available worker - otherwise queue and wait
#if PSI_SWEATER_USE_CALLER_THREAD
    // A caller that takes part never gets here with every worker taken (see
    // above), so it never queues everything and waits.
    BOOST_ASSUME( free_workers );
#endif // PSI_SWEATER_USE_CALLER_THREAD
    auto const queue_and_wait          { !free_workers };
    auto const use_caller_thread       { PSI_SWEATER_USE_CALLER_THREAD && !queue_and_wait };

#if PSI_SWEATER_USE_CALLER_THREAD
    completion_barrier.use_spin_wait( !queue_and_wait );
#endif // PSI_SWEATER_USE_CALLER_THREAD

    hardware_concurrency_t dispatched_parts;
    bool enqueue_succeeded;
#if PSI_SWEATER_HMP
    static_assert( PSI_SWEATER_EXACT_WORKER_SELECTION );
    // In case of recursive and concurrent (but incomplete) spreads we skip
    // HMP logic (because the logic itself would need tweaking and
    // additional tracking of which cluster cores/workers are actually
    // free).
    if ( hmp && !items_in_shop )
    {
        BOOST_ASSERT_MSG( hmp_clusters.number_of_clusters, "HMP not configured" );
        BOOST_ASSUME( hmp_clusters.number_of_clusters <= hmp_clusters.max_clusters );
        BOOST_ASSUME( !thrd_lite::slow_thread_signals );

        // Leftovers of the original (pre-work-stealing/pre-July 2021) HMP
        // logic which 'cooperate good enough' with the work-stealing logic
        // performed in/by dispatch_workers(). TODO: revisit this for a new
        // approach tailored around work-stealing.

        std::uint8_t number_used_of_clusters{ 0 };
        iterations_t hmp_distributions[ hmp_clusters.max_clusters ];
        {
            iterations_t iteration{ 0 };
            for ( auto cluster{ 0 }; cluster < hmp_clusters.number_of_clusters; ++cluster )
            {
                auto const cluster_power              { hmp_clusters.power[ cluster ] };
                auto const cluster_cores              { hmp_clusters.cores[ cluster ] };
                auto const weight_factor              { hmp_clusters.max_power        };
                auto const weighted_cluster_iterations{ iterations * cluster_power / weight_factor };
                auto const remaining_iterations       { static_cast<iterations_t>( iterations - iteration ) };
                auto const cluster_iterations
                {
                    std::min
                    (
                        remaining_iterations,
                        std::max<iterations_t>
                        (
                            weighted_cluster_iterations,
                            // this also makes sure we use all cores of this cluster
                            // before moving to the next one (i.e. even if
                            // parallelizable_iterations_count == 1)
                            parallelizable_iterations_count * cluster_cores
                        )
                    )
                };
                if ( PSI_UNLIKELY( !cluster_iterations ) ) // handle small spreads (w/ iterations < number of cores)
                    break;
                hmp_distributions[ cluster ]  = cluster_iterations;
                iteration                    += cluster_iterations;
                ++number_used_of_clusters;
            }
            BOOST_ASSUME( iteration <= iterations );
            BOOST_ASSUME( ( number_used_of_clusters > 0 ) && ( number_used_of_clusters <= hmp_clusters.max_clusters ) );
            auto const remaining_iterations{ iterations - iteration };
            BOOST_ASSERT( remaining_iterations < hmp_distributions[ number_used_of_clusters - 1 ] );
            hmp_distributions[ 0 ] += remaining_iterations; // add to strongest cluster
        }

        iterations_t           caller_thread_end_iteration{ 0 };
        iterations_t           iteration                  { 0 };
        hardware_concurrency_t worker                     { 0 };
        for ( auto cluster{ 0 }; cluster < number_used_of_clusters; ++cluster )
        {
            auto const cluster_iterations        { hmp_distributions [ cluster ]      };
            auto       cluster_cores             { hmp_clusters.cores[ cluster ]      };
            auto       per_core_iterations       { cluster_iterations / cluster_cores };
            auto       parts_with_extra_iteration{ cluster_iterations % cluster_cores };

            if ( use_caller_thread && ( cluster == 0 ) )
            {
                BOOST_ASSUME( iteration == 0 );
                auto const extra_iteration{ parts_with_extra_iteration != 0 };
                caller_thread_end_iteration  = per_core_iterations + extra_iteration;
                iteration = caller_thread_end_iteration;
                --cluster_cores;
                parts_with_extra_iteration -= extra_iteration;
            }

            std::tie( worker, iteration ) = dispatch_workers( worker, iteration, cluster_cores, per_core_iterations, parts_with_extra_iteration, iterations, completion_barrier, work_part_template );
        }
        enqueue_succeeded = true; //...mrmlj...

        if ( PSI_LIKELY( use_caller_thread ) ) [[ likely ]]
        {
            perform_caller_work( caller_thread_end_iteration, work_part_template, completion_barrier );
        }

        dispatched_parts = worker;
    }
    else // !HMP || items_in_shop
#endif // PSI_SWEATER_HMP
    {
        auto parallelizable_parts           { std::max<iterations_t>( 1, iterations / parallelizable_iterations_count ) };
        auto number_of_work_parts           { static_cast<hardware_concurrency_t>( std::min<iterations_t>( parallelizable_parts, max_work_parts ) ) };
        auto number_of_dispatched_work_parts{ static_cast<hardware_concurrency_t>( std::max<int>( 0, number_of_work_parts - use_caller_thread ) ) };

        auto iterations_per_part       { iterations / number_of_work_parts };
        auto parts_with_extra_iteration{ iterations % number_of_work_parts };

#   if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
        BOOST_ASSUME( number_of_dispatched_work_parts <= ( PSI_SWEATER_MAX_HARDWARE_CONCURRENCY - PSI_SWEATER_USE_CALLER_THREAD ) );
#   endif // PSI_SWEATER_MAX_HARDWARE_CONCURRENCY

        iterations_t iteration{ 0 };
        iterations_t caller_thread_end_iteration{ 0 };
        if ( use_caller_thread )
        {
            auto const extra_iteration{ parts_with_extra_iteration != 0 };
            caller_thread_end_iteration  = iterations_per_part + extra_iteration;
            iteration                    = caller_thread_end_iteration;
            parts_with_extra_iteration  -= extra_iteration;
        }

#   if PSI_SWEATER_EXACT_WORKER_SELECTION
        // When there are items_in_shop fallback to the shared queue (as
        // there is currently no tracking which queues/workers are taken).
        if ( !thrd_lite::slow_thread_signals && !items_in_shop ) [[ likely ]]
        {
            iteration = dispatch_workers( 0, iteration, number_of_dispatched_work_parts, iterations_per_part, parts_with_extra_iteration, iterations, completion_barrier, work_part_template ).second;
            BOOST_ASSUME( iteration <= iterations );
            enqueue_succeeded = true; //...mrmlj...
        }
        else
#   endif
        if ( PSI_LIKELY( number_of_dispatched_work_parts ) )
        { // Also serves as a slow_thread_signals fallback and items_in_shop 'handler'.
            if ( !items_in_shop )
            {
                // Slice up the parts for work stealing (unless there are other
                // active spreads - there's work to steal so don't create
                // unnecessary queue traffic).
                auto const stealing_division{ spread_work_stealing_division.load( std::memory_order_relaxed ) };
                BOOST_ASSUME( stealing_division <= spread_work_stealing_division_max );
                BOOST_ASSUME( iteration + iterations_per_part * number_of_dispatched_work_parts + parts_with_extra_iteration == iterations );
                auto const slice_div
                {
                    static_cast<std::uint8_t>
                    (
                        std::min<iterations_t>( stealing_division, std::max<iterations_t>( iterations_per_part, 1 ) ) // handle zero iterations_per_part
                    )
                };
                parts_with_extra_iteration      += ( iterations_per_part % slice_div ) * number_of_dispatched_work_parts;
                iterations_per_part             /= slice_div;
                number_of_dispatched_work_parts *= slice_div;
                BOOST_ASSUME( iteration + iterations_per_part * number_of_dispatched_work_parts + parts_with_extra_iteration == iterations );
            }

            events::worker_bulk_enqueue_begin( number_of_dispatched_work_parts );
            /// \note MSVC does not support VLAs but has an alloca that returns (16
            /// byte) aligned memory. Clang's alloca is unaligned and it does not
            /// support VLAs of non-POD types. GCC has a (16 byte) aligned alloca
            /// and supports VLAs of non-POD types
            /// (https://gcc.gnu.org/bugzilla/show_bug.cgi?id=19131).
            /// Regardless of any of this a work_t VLA is not used to avoid needless
            /// default construction of its members.
            /// The code below is safe with noexcept enqueue and noexcept
            /// destructible and constructible work_ts.
            ///                                   (21.01.2017.) (Domagoj Saric)
#       ifdef BOOST_MSVC
            auto const dispatched_work_parts{ static_cast<work_t *>( alloca( number_of_dispatched_work_parts * sizeof( work_t ) ) ) };
#       else
            alignas( work_t ) char dispatched_work_parts_storage[ number_of_dispatched_work_parts * sizeof( work_t ) ];
            auto * const BOOST_MAY_ALIAS dispatched_work_parts{ reinterpret_cast<work_t *>( dispatched_work_parts_storage ) }; // GCC 11 ICEs w/o the asterisk
#       endif // BOOST_MSVC

            for ( hardware_concurrency_t work_part{ 0 }; work_part < number_of_dispatched_work_parts; ++work_part )
            {
                auto const start_iteration{ iteration };
                auto const extra_iteration{ work_part < parts_with_extra_iteration };
                auto const end_iteration  { static_cast<iterations_t>( start_iteration + iterations_per_part + extra_iteration ) };
                auto const placeholder{ &dispatched_work_parts[ work_part ] };
                auto & work_chunk { *new ( placeholder ) work_t{ work_part_template } };
                auto & chunk_setup{ work_chunk.target_as<spread_work_base>() };
                chunk_setup.start_iteration = start_iteration;
                chunk_setup.  end_iteration =   end_iteration;
                BOOST_ASSUME( chunk_setup.start_iteration < chunk_setup.end_iteration );
                iteration = end_iteration;
            }
            BOOST_ASSUME( iteration == iterations );

            work_added_untracked( number_of_dispatched_work_parts );
            // Has to be initialized before enqueuing (to support spinning waits in workers -
            // where trivial work would get dequeued and executed (and 'arrived at') before
            // this thread could enter the if ( enqueue_succeeded ) block and initialize the
            // the barrier there).
            completion_barrier.initialize( number_of_dispatched_work_parts );
            enqueue_succeeded = queue_.enqueue_bulk
            (
                std::make_move_iterator( dispatched_work_parts ),
                number_of_dispatched_work_parts
            );
            events::worker_bulk_enqueue_end();
            if ( PSI_LIKELY( enqueue_succeeded ) )
            {
                events::worker_bulk_signal_begin( number_of_dispatched_work_parts );
#           if !PSI_SWEATER_EXACT_WORKER_SELECTION || defined( __ANDROID__ ) // Android also has the fallback work_semaphore_ for slow_thread_signals devices
                if ( thrd_lite::slow_thread_signals )
                    work_semaphore_.signal( number_of_dispatched_work_parts );
                else
#           endif
                    wake_idle( number_of_dispatched_work_parts, no_worker );
                events::worker_bulk_signal_end();
            }
            else
            {
                completion_barrier.initialize( 0 );
                caller_thread_end_iteration = iterations;
            }

            for ( hardware_concurrency_t work_part{ 0 }; work_part < number_of_dispatched_work_parts; ++work_part )
            {
                dispatched_work_parts[ work_part ].~work_t();
            }
        }
        else // no dispatched parts
        {
#       if PSI_SWEATER_USE_CALLER_THREAD
            BOOST_ASSUME( caller_thread_end_iteration == iterations );
            completion_barrier.initialize( 0 );
            enqueue_succeeded = true;
#       else
            BOOST_UNREACHABLE();
#       endif
        }

        if ( caller_thread_end_iteration ) // use_caller_thread or enqueue failed
        {
            perform_caller_work( caller_thread_end_iteration, work_part_template, completion_barrier );
        }

        dispatched_parts = number_of_dispatched_work_parts;
    } // !HMP

    // Caller work stealing
    if ( !queue_and_wait && !queue_.empty() )
    {
        events::caller_stolen_work_begin();
        work_t work;
        std::uint32_t stolen_items{ 0 };
        while ( true )
        {
            {
                // Support concurrent spreads (tokens aren't thread-safe).
                std::scoped_lock<thrd_lite::spin_lock> const token_lock{ consumer_token_mutex_ };
                if ( !queue_.dequeue( work, consumer_token_ ) )
                    break;
            }
            work();
            work_completed();
            ++stolen_items;
        }
        events::caller_stolen_work_end( stolen_items );
    }

#if PSI_SWEATER_USE_CALLER_THREAD
    if ( !queue_and_wait )
    {
        if ( !completion_barrier.everyone_arrived() )
        {
            // Increase work-splitting if the worker has to wait/stall (having no work to steal).
            BOOST_ASSUME( dispatched_parts );
            events::caller_join_begin( use_caller_thread );
            auto const stalled
            {
                completion_barrier.spin_wait
                (
#               if PSI_SWEATER_SPIN_BEFORE_SUSPENSION
                    caller_spin_count
#               endif // PSI_SWEATER_SPIN_BEFORE_SUSPENSION
                )
            };
            events::caller_join_end();
            if ( stalled )
            {
                // Concurrent spreads race on this adaptive knob by design --
                // relaxed atomics make that defined. CAS (rather than a blind
                // store) so a concurrently-advanced value is never regressed;
                // on CAS failure someone else already bumped it -- good enough,
                // no retry needed for a monotone heuristic.
                auto current{ spread_work_stealing_division.load( std::memory_order_relaxed ) };
                events::caller_stalled( current );
                if ( current < spread_work_stealing_division_max )
                {
                    spread_work_stealing_division.compare_exchange_strong( current, static_cast<std::uint8_t>( current + 1 ), std::memory_order_relaxed, std::memory_order_relaxed );
                }
            }
        }
    }
    else
#endif // PSI_SWEATER_USE_CALLER_THREAD
    {
        events::caller_join_begin( use_caller_thread );
        completion_barrier.wait();
        events::caller_join_end();
    }

    events::spread_end( dispatched_parts, use_caller_thread );
    return enqueue_succeeded;
}


// A spread whose iterations are claimed, piece by piece, by whoever gets to
// them, instead of being handed out up front. Used when the caller cannot count
// on the workers: it is itself a worker of this pool (a recursive spread) or
// every worker is taken. The caller claims pieces like everybody else, so the
// spread completes even if no worker ever turns up, and it waits only for
// pieces that are already running. What is queued for the workers is an
// invitation to help, not a part of the work: one that is picked up after the
// last piece was claimed does nothing. Invitations outlive the call (hence the
// heap and the reference count), but the caller's work object is touched only
// between a successful claim and the arrival that follows it, both of which
// happen while the caller is still inside the call.
// An invitation is an item of the shop like any other until a worker gets to
// it: it counts in number_of_items(), so a spread from outside the pool that
// finds one queued takes the path for a shop that has work, and whoever takes
// items from the queue (a worker, or an outside caller waiting for its own
// spread) may pick it up and help with a spread that is not its own until its
// pieces run out. A worker that waits for its own nested spread never does:
// it takes nothing from the queue.
struct alignas( thrd_lite::destructive_interference_size ) shop::shared_spread
{
    using cursor_t = std::uint64_t; // wider than iterations_t: late claims overshoot the end

    shared_spread
    (
        shop                         &       parent_shop,
        spread_work_template_t const &       work_part_template,
        iterations_t                   const iterations,
        iterations_t                   const iterations_per_piece,
        hardware_concurrency_t         const invitations
    ) noexcept
        :
        parent    { parent_shop          },
        piece     { work_part_template   },
        end       { iterations           },
        piece_size{ iterations_per_piece },
        references{ static_cast<hardware_concurrency_t>( invitations + 1 ) }
    {
        piece.target_as<spread_work_base>().p_completion_barrier = &running;
    }

    bool all_claimed() const noexcept { return next.load( std::memory_order_relaxed ) >= end; }

    void run_pieces() noexcept
    {
        // Claims are made with an arrival already announced: once the caller
        // has seen a claim fail and, after that, nobody announced, every later
        // claim fails as well.
        running.add_expected_arrival();
        for ( ; ; )
        {
            auto const start{ next.fetch_add( piece_size ) };
            if ( start >= end )
                break;
            auto   claimed{ piece };
            auto & setup  { claimed.target_as<spread_work_base>() };
            setup.start_iteration = static_cast<iterations_t>( start );
            setup.  end_iteration = static_cast<iterations_t>( std::min<cursor_t>( start + piece_size, end ) );
            running.add_expected_arrival();
            claimed(); // arrives
        }
        running.arrive();
    }

    void release() noexcept
    {
        if ( references.fetch_sub( 1, std::memory_order_acq_rel ) == 1 )
            delete this;
    }

    struct invitation
    {
        void operator()() noexcept
        {
            auto & spread{ *p_spread };
            auto & parent{ spread.parent };
            auto const still_queued{ parent.queued_helpers_.fetch_sub( 1, std::memory_order_relaxed ) - 1 };
            if ( !spread.all_claimed() )
            {
                // Pass the wake on before starting: the caller woke only one
                // of the sleeping workers, and each worker that finds something
                // left to do wakes two more, for as long as invitations are
                // waiting.
                if ( still_queued > 0 )
                    parent.wake_idle( 2, ( this_threads_shop == &parent ) ? this_threads_worker : no_worker );
                spread.run_pieces();
            }
            spread.release();
        }
        shared_spread * p_spread;
    }; // struct invitation

    shop                              & parent    ;
    spread_work_template_t              piece     ;
    cursor_t                      const end       ;
    iterations_t                  const piece_size;
    thrd_lite::barrier                  running   ; // pieces being run and claims being made
    std::atomic<hardware_concurrency_t> references;
    alignas( thrd_lite::destructive_interference_size )
    std::atomic<cursor_t>               next{ 0 } ;
}; // struct shared_spread

BOOST_NOINLINE
bool shop::spread_with_helpers
(
    spread_work_template_t const &       work_part_template,
    iterations_t                   const iterations,
    iterations_t                         parallelizable_iterations_count,
    thrd_lite::barrier           &       completion_barrier,
    bool                           const caller_is_worker
) noexcept
{
#if !PSI_SWEATER_USE_PARALLELIZATION_COST
    parallelizable_iterations_count = 1;
#endif // PSI_SWEATER_USE_PARALLELIZATION_COST

    auto const worker_threads{ static_cast<hardware_concurrency_t>( number_of_worker_threads() ) };
    auto const other_workers { static_cast<hardware_concurrency_t>( worker_threads - caller_is_worker ) };
    auto const parts         { static_cast<hardware_concurrency_t>( std::min<iterations_t>( std::max<iterations_t>( 1, iterations / parallelizable_iterations_count ), other_workers + 1U ) ) };
    // An invitation stays queued until a worker gets to it, so a caller that
    // keeps spreading while the workers stay busy must not keep adding them:
    // never more outstanding than there are workers to pick them up. The
    // limit is the shop's, not the spread's: while one spread's invitations
    // wait for busy workers, other spreads started in the meantime invite
    // fewer workers, or none and run on their caller. The room is claimed
    // with the add itself (and the excess given back) so that concurrent
    // callers cannot overbook it.
    auto const wanted_most   { static_cast<hardware_concurrency_t>( parts - 1 ) };
    auto const outstanding   { queued_helpers_.fetch_add( wanted_most, std::memory_order_relaxed ) };
    auto const room          { static_cast<hardware_concurrency_t>( std::max<std::int64_t>( 0, std::int64_t{ worker_threads } - outstanding ) ) };
    auto const wanted        { std::min<hardware_concurrency_t>( wanted_most, room ) };
    queued_helpers_.fetch_sub( wanted_most - wanted, std::memory_order_relaxed );

    shared_spread * p_spread{ nullptr };
    if ( wanted )
    {
        // A few pieces per participant, so that whoever is faster, or turns
        // up later, still finds some left. Not the adaptive division of the
        // plain path: that one grows when callers stall waiting for parts that
        // were handed out up front, which cannot happen here, and every piece
        // is a claim on a counter that all the participants share.
        auto const piece_size{ std::max<iterations_t>( 1, iterations / ( static_cast<iterations_t>( wanted + 1 ) * spread_work_stealing_division_min ) ) };
        p_spread = new ( std::nothrow ) shared_spread{ *this, work_part_template, iterations, piece_size, wanted };
    }
    if ( !p_spread )
    {
        queued_helpers_.fetch_sub( wanted, std::memory_order_relaxed );
        perform_caller_work( iterations, work_part_template, completion_barrier );
        return true;
    }

    hardware_concurrency_t invited{ 0 };
    for ( ; invited < wanted; ++invited )
    {
        work_added_untracked();
        if ( PSI_UNLIKELY( !queue_.enqueue( shared_spread::invitation{ p_spread } ) ) )
        {
            work_completed();
            break;
        }
    }
    for ( auto unsent{ invited }; unsent < wanted; ++unsent )
    {
        queued_helpers_.fetch_sub( 1, std::memory_order_relaxed );
        p_spread->release();
    }
    if ( invited )
        wake_idle( 1, caller_is_worker ? this_threads_worker : no_worker ); // the helpers wake the rest, see shared_spread::invitation

    events::caller_work_begin( iterations );
    work_added_untracked();
    p_spread->run_pieces();
    work_completed      ();
    events::caller_work_end();

    events::caller_join_begin( false );
    p_spread->running.wait();
    events::caller_join_end();

    p_spread->release();
    events::spread_end( invited, true );
    return true;
}

void shop::wake_all_workers() noexcept
{
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    if ( !thrd_lite::slow_thread_signals )
    {
        for ( auto & worker : pool_ )
            worker.notify();
    }
    else
#endif
    {
#   if !PSI_SWEATER_EXACT_WORKER_SELECTION || defined( __ANDROID__ )
        work_semaphore_.signal( number_of_worker_threads() );
#   else
        BOOST_UNREACHABLE();
#   endif
    }
}

// The fire path accounts for every item: inlined into the callers (with LTO
// also into fire_and_forget() in the consumer's translation units), see
// PSI_SWEATER_LTO_INLINE.
PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_GCC_OR_CLANG_DISABLE( -Wattributes ) // GCC: always_inline without inline, see PSI_SWEATER_LTO_INLINE
//...mrmlj...allowing underflow/overflow because of late fetch_add in fire_and_forget and concurrent invocation 'races'
PSI_SWEATER_LTO_INLINE
void shop::work_added    ( hardware_concurrency_t const items ) noexcept
{
    work_items_.fetch_add( items, std::memory_order_acquire );
    if ( items ) { detail::in_flight_inc(); }
}
PSI_SWEATER_LTO_INLINE
void shop::work_added_untracked( hardware_concurrency_t const items ) noexcept
{
    work_items_.fetch_add( items, std::memory_order_acquire );
}
PSI_SWEATER_LTO_INLINE
void shop::work_completed(                                    ) noexcept { /*thrd_lite::detail::underflow_checked_dec( work_items_        );*/ work_items_.fetch_sub( 1    , std::memory_order_release ); }
PSI_WARNING_DISABLE_POP()

#if PSI_SWEATER_EXACT_WORKER_SELECTION
shop::worker_thread & shop::next_dispatch_target() noexcept
{
    auto const workers{ number_of_worker_threads() };
    BOOST_ASSUME( workers > 0 );
    // Depth-bounded sticky dispatch: stay on the current target while its
    // backlog is small, spill to another worker only once it piles up. The
    // backlog proxy is the target's event semaphore's unconsumed-token count
    // (one signal per enqueued item; an awake worker burns leftover tokens
    // through its empty-drain wait() cycles, so the count only accumulates
    // while the worker is BUSY -- exactly the "this one needs help" signal).
    // Signaling a non-parked worker is syscall-free (the semaphore's exact
    // sleeper accounting), so a serial-ish stream of fires keeps hitting the
    // same warm, awake worker at fetch_add cost per item -- profiling showed
    // the previous unconditional round-robin (advance whenever ANY work was
    // in flight) scattered every burst across the whole pool, each item
    // waking a worker that had just drained its single item and parked
    // (~3/4 of the fire path's cost was the per-item wake syscall). Real,
    // non-trivial work fills the target's backlog past the threshold and
    // spills, progressively engaging the pool -- so parallelism is preserved
    // where it matters (items long enough to overlap) and traded for syscall
    // elision only where it does not (items shorter than the dispatch cost).
    // The stealing dequeue path remains the backstop for any imbalance.
    // The token count is of signals not yet taken, and a worker has already
    // taken the one for the item it runs, so that item does not show: by the
    // count a worker busy with one item looks like an idle one. executing_
    // tells the two apart: an item queued behind a running one would wait for
    // it to finish, however long that takes, while the rest of the pool sleeps
    // (sleeping workers steal only once signalled). Neither value says how
    // long an item runs.
    constexpr std::int32_t sticky_dispatch_depth{ 2 };
    auto const rotor { dispatch_rotor_.load( std::memory_order_relaxed ) };
    auto &     target{ pool_[ static_cast<hardware_concurrency_t>( rotor % workers ) ] };
    if ( !target.executing_.load( std::memory_order_relaxed ) && ( target.event_.pending() <= sticky_dispatch_depth ) ) [[ likely ]]
        return target;
    // Spill to a worker that waits for work, if there is one...
    for ( hardware_concurrency_t word{ 0 }; word * idle_group < workers; ++word )
    {
        auto const idle{ idle_[ word ].bits.load( std::memory_order_relaxed ) };
        if ( idle )
        {
            auto const found{ static_cast<hardware_concurrency_t>( word * idle_group + std::countr_zero( idle ) ) };
            dispatch_rotor_.store( found, std::memory_order_relaxed );
            return pool_[ found ];
        }
    }
    // ...or spread the backlog round-robin when nobody waits.
    auto const next{ dispatch_rotor_.fetch_add( 1, std::memory_order_relaxed ) + 1 };
    return pool_[ static_cast<hardware_concurrency_t>( next % workers ) ];
}

bool shop::enqueue_fire( work_t && work ) noexcept
{
    return enqueue_on( next_dispatch_target(), std::move( work ) );
}

// The target may be running an item (it started since it was picked, or every
// worker was busy), leaving the work queued behind it. The enqueuer half of the
// busy pairing (see fence_after_rmw(); its partner is run() in worker_loop()):
// signal the target's event_, fence, read its executing_; if set, an idle
// worker is woken to steal.
bool shop::enqueue_on( worker_thread & target, work_t && work ) noexcept
{
    auto const enqueued{ target.enqueue( std::move( work ), queue_ ) }; // publishes with the signal's fetch_add on event_
    fence_after_rmw();
    if ( target.executing_.load( std::memory_order_relaxed ) ) [[ unlikely ]]
        wake_idle( 1, static_cast<hardware_concurrency_t>( &target - &pool_[ 0 ] ) );
    return enqueued;
}

void shop::set_idle( hardware_concurrency_t const worker_index ) noexcept
{
    idle_[ worker_index / idle_group ].bits.fetch_or( std::uint64_t{ 1 } << ( worker_index % idle_group ), std::memory_order_seq_cst );
    fence_after_rmw();
}

void shop::withdraw_idle( hardware_concurrency_t const worker_index ) noexcept
{
    auto const bit { std::uint64_t{ 1 } << ( worker_index % idle_group ) };
    auto &     word{ idle_[ worker_index / idle_group ].bits };
    if ( word.load( std::memory_order_relaxed ) & bit ) // not claimed
        word.fetch_and( ~bit, std::memory_order_relaxed );
}

PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_GCC_OR_CLANG_DISABLE( -Wattributes ) // GCC: always_inline without inline, see PSI_SWEATER_LTO_INLINE
PSI_SWEATER_LTO_INLINE
void shop::worker_thread::notify() noexcept { event_.signal(); }
PSI_WARNING_DISABLE_POP()

bool shop::worker_thread::enqueue( work_t && __restrict work, my_queue & __restrict queue ) noexcept
{
    BOOST_ASSUME( !thrd_lite::slow_thread_signals );
    bool success;
    {
        std::scoped_lock<thrd_lite::spin_lock> const token_lock{ token_mutex_ };
        success = queue.enqueue( std::move( work ), *token_ );
    }
    notify();
    return success;
}

bool shop::worker_thread::enqueue( std::move_iterator< work_t * > const p_work, hardware_concurrency_t const number_of_items, my_queue & __restrict queue, bool const notify_worker /*= true*/ ) noexcept
{
    BOOST_ASSUME( !thrd_lite::slow_thread_signals );
    BOOST_ASSERT( number_of_items                 );
    bool success;
    {
        std::scoped_lock<thrd_lite::spin_lock> const token_lock{ token_mutex_ };
        success = queue.enqueue_bulk( *token_, p_work, number_of_items );
    }
    if ( notify_worker )
    {
        notify();
    }
    return success;
}

bool shop::claim_idle( hardware_concurrency_t const worker_index ) noexcept
{
    auto const bit{ std::uint64_t{ 1 } << ( worker_index % idle_group ) };
    auto &     word{ idle_[ worker_index / idle_group ].bits };
    if ( !( word.load( std::memory_order_relaxed ) & bit ) || !( word.fetch_and( ~bit, std::memory_order_seq_cst ) & bit ) )
        return false;
    pool_[ worker_index ].notify(); // the bit was set: it is ours to signal
    return true;
}

// Spread wake propagation: a worker woken with (spread) work still in
// flight wakes its two children in the binary wake tree over ABSOLUTE
// worker indices, rooted at worker 0 (children of i are 2i+1 / 2i+2 --
// which matches the dispatch origin, since the non-HMP dispatch path
// always starts handing out slices at worker 0). This gives log2(N) wake
// depth without the caller serially paying one wake syscall per worker on
// its critical path (the measured dominant term of small-spread joins: one
// syscall per worker, ~1-4 us each). The caller wakes only the tree root;
// propagation is a heuristic best-effort -- a chain that skips a worker
// (HMP dispatch starting mid-pool, a worker draining the queue early, a
// worker that is not idle) simply means the remaining work is done by the
// already-awake threads and the (always-participating, work-stealing)
// caller. The children are the workers whose queues the slices were handed
// to, which is why they and not just any idle workers are woken here.
void shop::propagate_spread_wake( hardware_concurrency_t const worker_index ) noexcept
{
    auto const workers{ number_of_worker_threads() };
    auto const left   { static_cast<hardware_concurrency_t>( 2 * worker_index + 1 ) };
    auto const right  { static_cast<hardware_concurrency_t>( 2 * worker_index + 2 ) };
    if ( left  < workers ) { claim_idle( left  ); }
    if ( right < workers ) { claim_idle( right ); }
}

#endif // PSI_SWEATER_EXACT_WORKER_SELECTION

hardware_concurrency_t shop::wake_idle( hardware_concurrency_t count, [[ maybe_unused ]] hardware_concurrency_t const skip ) noexcept
{
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    if ( !thrd_lite::slow_thread_signals )
    {
        std::atomic_thread_fence( std::memory_order_seq_cst ); // producer half of the idle pairing (see fence_after_rmw()); its partner is set_idle()
        hardware_concurrency_t woken{ 0 };
        auto const words{ ( number_of_worker_threads() + idle_group - 1U ) / idle_group };
        for ( hardware_concurrency_t word_index{ 0 }; ( word_index < words ) && count; ++word_index )
        {
            auto & word{ idle_[ word_index ].bits };
            auto   idle{ word.load( std::memory_order_relaxed ) };
            if ( ( skip != no_worker ) && ( skip / idle_group == word_index ) )
                idle &= ~( std::uint64_t{ 1 } << ( skip % idle_group ) );
            while ( idle && count )
            {
                auto const bit_index{ static_cast<unsigned>( std::countr_zero( idle ) ) };
                idle &= idle - 1;
                if ( claim_idle( static_cast<hardware_concurrency_t>( word_index * idle_group + bit_index ) ) )
                {
                    ++woken;
                    --count;
                }
            }
        }
        return woken;
    }
#endif // EWS
#if !PSI_SWEATER_EXACT_WORKER_SELECTION || defined( __ANDROID__ )
    work_semaphore_.signal( count );
    return count;
#else
    BOOST_UNREACHABLE();
#endif
}

#ifdef __clang__
#pragma clang diagnostic pop
#endif // clang

//------------------------------------------------------------------------------
} // namespace psi::sweater::generic
//------------------------------------------------------------------------------
