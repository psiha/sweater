//==============================================================================
// Adversarial and stress coverage of psi::sweater::shop's dispatch and thread
// pool: bursts of fired work, concurrent producers, work fired while workers
// are held by blocked tasks, and the process-wide (not per-shop) meaning of
// in_flight_count() and wait_until_idle(). sweater_smoke_test has the basic
// single-shot cases.
//==============================================================================

#include <psi/sweater/sweater.hpp>

#include "affinity_relaunch.hpp"
#include "test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

// The generic pool calls events::worker_thread_init() on each of its threads
// before the thread looks for work. Where that is a weak symbol (see
// generic.cpp) this overrides it, so that a test can delay the start of workers.
// events::worker_sleep_end() is overridden to see which workers were woken.
#if defined( PSI_SWEATER_HAS_WORKER_INIT_HOOK ) && PSI_SWEATER_HAS_WORKER_INIT_HOOK
#   define SWEATER_TEST_HOOKS_WORKERS 1
namespace delayed_start
{
    std::atomic<bool    > first       { false }; // worker 0 waits while this is set
    std::atomic<unsigned> others_below{ 0     }; // and so do the other workers with an index below this
} // namespace delayed_start
namespace woken_workers { std::atomic<std::uint64_t> seen{ 0 }; } // a bit for each of the first 64 workers
void psi::sweater::generic::events::worker_sleep_end( hardware_concurrency_t const worker_index ) noexcept
{
    if ( worker_index < 64 )
        woken_workers::seen.fetch_or( std::uint64_t{ 1 } << worker_index, std::memory_order_relaxed );
}
void psi::sweater::generic::events::worker_thread_init( hardware_concurrency_t const worker_index ) noexcept
{
    while ( worker_index ? ( worker_index < delayed_start::others_below ) : delayed_start::first.load() )
        std::this_thread::sleep_for( std::chrono::microseconds{ 100 } );
}
#else
#   define SWEATER_TEST_HOOKS_WORKERS 0
#endif

//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

namespace
{
    auto const stress_deadline{ std::chrono::seconds{ 10 } };
} // anonymous namespace

// Burst-enqueue a batch of fire_and_forget work, then confirm it all
// completes via wait_until_idle() before the shop goes out of scope.
//
// This was originally written assuming shop::~shop() itself guarantees a
// full drain (true for the generic implementation, whose
// worker_loop_impl drains its queue to empty before honoring the shutdown
// flag) -- but that is NOT a cross-platform guarantee: windows.hpp's and
// apple.hpp's shop are explicitly *stateless* and submit fire_and_forget
// work to the OS's shared, process-wide thread pool (Windows Thread Pool
// API / GCD's global dispatch queue) with no per-shop thread to join on
// destruction. Destroying a shop there does not wait for anything --
// confirmed empirically (a burst of 2000 items regularly lost 10-60% of
// completions on Windows, with some `completed` counts exceeding
// items_per_iteration entirely, because leftover callbacks from a
// *previous*, already-"destroyed" iteration's shop were still running and
// writing into a reused stack slot). wait_until_idle() is the actual,
// documented, portable way to know fire_and_forget work has finished; this
// test now pins that down instead of an implementation detail of one
// implementation.
TEST( SweatShopStress, BurstEnqueueThenWaitDrainsAllWork )
{
    auto constexpr iterations{ 25 };
    auto constexpr items_per_iteration{ 2000 };

    for ( auto iter{ 0 }; iter < iterations; ++iter )
    {
        std::atomic<int> completed{ 0 };
        {
            shop work_shop;
            for ( auto i{ 0 }; i < items_per_iteration; ++i )
            {
                work_shop.fire_and_forget( [&]() noexcept { completed.fetch_add( 1, std::memory_order_relaxed ); } );
            }
            ASSERT_TRUE( wait_until_idle( stress_deadline ) )
                << "iteration " << iter << ": burst-enqueued work did not drain within the stress deadline";
        }
        EXPECT_EQ( completed.load(), items_per_iteration )
            << "iteration " << iter << ": burst-enqueued work was not fully completed";
    }
}

// Many threads simultaneously hammering fire_and_forget/dispatch/spread_the_sweat
// on one shared shop. Nothing in sweater_smoke_test exercises concurrent
// producers at all (each of its three cases enqueues from a single thread).
TEST( SweatShopStress, ConcurrentProducersOnSharedShop )
{
    auto const producer_count{ std::max( 4u, std::thread::hardware_concurrency() ) };
    auto constexpr ops_per_producer{ 501 }; // multiple of 3 so i % 3 splits evenly across the three kinds below

    shop work_shop;
    std::atomic<std::size_t> fire_and_forget_count{ 0 };
    std::atomic<std::size_t> dispatch_count        { 0 };
    std::atomic<std::size_t> spread_count          { 0 };

    std::vector<std::thread> producers;
    producers.reserve( producer_count );
    for ( auto p{ 0u }; p < producer_count; ++p )
    {
        producers.emplace_back( [&]
        {
            for ( auto i{ 0 }; i < ops_per_producer; ++i )
            {
                switch ( i % 3 )
                {
                    case 0:
                        work_shop.fire_and_forget( [&]() noexcept { fire_and_forget_count.fetch_add( 1, std::memory_order_relaxed ); } );
                        break;
                    case 1:
                        // Alternate dispatch()/dispatch_lite() -- both funnel into
                        // dispatch_count the same way, so this adds concurrent-
                        // producer stress coverage for the leaner completion path
                        // without perturbing the per-kind count assertions below.
                        if ( i % 2 == 0 )
                            work_shop.dispatch     ( [&]() noexcept -> int { dispatch_count.fetch_add( 1, std::memory_order_relaxed ); return 0; } ).wait();
                        else
                            work_shop.dispatch_lite( [&]() noexcept -> int { dispatch_count.fetch_add( 1, std::memory_order_relaxed ); return 0; } ).wait();
                        break;
                    case 2:
                        work_shop.spread_the_sweat( 8, [&]( auto const start, auto const end ) noexcept
                        {
                            spread_count.fetch_add( static_cast<std::size_t>( end - start ), std::memory_order_relaxed );
                        } );
                        break;
                }
            }
        } );
    }
    for ( auto & producer : producers )
    {
        producer.join();
    }

    ASSERT_TRUE( wait_until_idle( stress_deadline ) ) << "the shop's work did not drain within the stress deadline";

    auto const expected_per_kind{ static_cast<std::size_t>( producer_count ) * ( ops_per_producer / 3 ) };
    EXPECT_EQ( fire_and_forget_count.load(), expected_per_kind );
    EXPECT_EQ( dispatch_count        .load(), expected_per_kind );
    EXPECT_EQ( spread_count          .load(), expected_per_kind * 8 );
}

// psi::sweater::detail::g_in_flight (dispatch_tracking.hpp) is a SINGLE
// process-wide atomic counter, not one per shop. This means wait_until_idle()
// called while only caring about one shop's work can still observe -- and
// block on -- a completely unrelated shop's in-flight work. This is surprising
// and easy to miss (there is no per-shop overload to reach for instead); pin it
// down explicitly rather than leaving it as an undocumented, untested behavior.
TEST( SweatShopStress, InFlightTrackingIsProcessWideNotPerShop )
{
    std::mutex              release_mutex;
    std::condition_variable release_cv;
    bool                    release{ false };
    std::atomic<bool>       busy_task_started{ false };

    shop idle_shop; // never given any work
    shop busy_shop; // holds one long-running in-flight task throughout

    busy_shop.fire_and_forget( [&]() noexcept
    {
        busy_task_started.store( true, std::memory_order_release );
        std::unique_lock lock{ release_mutex };
        release_cv.wait( lock, [&] { return release; } );
    } );

    while ( !busy_task_started.load( std::memory_order_acquire ) )
    {
        std::this_thread::yield();
    }

    // idle_shop has no work of its own, yet the process-wide tracker still
    // reports work in flight (busy_shop's blocked task) and a short-timeout
    // wait_until_idle() must NOT succeed while it's still blocked.
    EXPECT_GT( in_flight_count(), 0u );
    EXPECT_FALSE( wait_until_idle( std::chrono::milliseconds{ 200 } ) )
        << "wait_until_idle() returned true while an unrelated shop's task was still in flight";

    {
        std::scoped_lock lock{ release_mutex };
        release = true;
    }
    release_cv.notify_one();

    EXPECT_TRUE( wait_until_idle( stress_deadline ) );
    (void)idle_shop;
}

// An item that runs is in flight for as long as it runs, whatever the items that
// it fires do: they may run, and be counted as done, before the call that fired
// them returns.
TEST( SweatShopStress, InFlightCountIsNotZeroWhileAnItemFiresOthers )
{
    constexpr unsigned rounds{ 20 };
    constexpr unsigned items { 2000 };

    shop work_shop;
    if ( test::worker_threads( work_shop ) < 2 )
        GTEST_SKIP() << "needs at least two worker threads";

    std::uint64_t polls{ 0 };
    std::uint64_t zeros{ 0 };
    for ( auto round{ 0u }; round < rounds; ++round )
    {
        std::atomic<bool> firing{ false };
        std::atomic<bool> fired { false };
        work_shop.fire_and_forget( [ & ]() noexcept
        {
            firing.store( true, std::memory_order_release );
            for ( auto item{ 0u }; item < items; ++item )
                work_shop.fire_and_forget( []() noexcept {} );
            fired.store( true, std::memory_order_release );
        } );
        while ( !firing.load( std::memory_order_acquire ) )
            std::this_thread::yield();
        for ( ; ; )
        {
            auto const count{ in_flight_count() };
            if ( fired.load( std::memory_order_acquire ) ) // read after the count: the item was still running when it was taken
                break;
            ++polls;
            zeros += ( count == 0 );
        }
        ASSERT_TRUE( wait_until_idle( stress_deadline ) );
    }
    EXPECT_EQ( zeros, 0u ) << "of " << polls << " polls";
}

namespace
{
    using test::wait_for;
    using test::spin_for;
    using test::worker_threads;

    // Occupies `blockers` workers with tasks that block until released, each
    // fired only after the previous one has started (so every blocker holds a
    // distinct worker - and each of them has to get past the ones already
    // blocked), then fires `probes` short tasks: while at least one worker is
    // still free they must all complete without the blockers being released.
    // The flags the tasks use are declared before the shop, so they outlive
    // its destructor, which joins the workers. The release flag is raised on
    // every exit path before the shop is destroyed (the workers would
    // otherwise never finish their blocked task).
    void probes_complete_while_workers_are_blocked( unsigned const blockers, unsigned const probes )
    {
        auto const let_idle_workers_fall_asleep{ [] { std::this_thread::sleep_for( std::chrono::milliseconds{ 50 } ); } };

        std::atomic<bool    > release{ false };
        std::atomic<unsigned> started{ 0     };
        std::atomic<unsigned> probed { 0     };
        shop                  work_shop;
        test::releases_on_exit const guard{ release };

        // Workers still starting up would pick the blockers up regardless of
        // where they were queued.
        let_idle_workers_fall_asleep();

        for ( auto b{ 0u }; b < blockers; ++b )
        {
            work_shop.fire_and_forget( [&]() noexcept
            {
                started.fetch_add( 1, std::memory_order_release );
                release.wait( false, std::memory_order_acquire );
            } );
            ASSERT_TRUE( wait_for( [&] { return started.load( std::memory_order_acquire ) == b + 1; }, std::chrono::seconds{ 2 } ) )
                << "blocker " << b << " did not start while " << work_shop.number_of_workers() - b << " workers were free";
        }

        // Workers woken along with the blockers would otherwise pick the probes
        // up by chance while still looking for work.
        let_idle_workers_fall_asleep();

        for ( auto p{ 0u }; p < probes; ++p )
        {
            work_shop.fire_and_forget( [&]() noexcept { probed.fetch_add( 1, std::memory_order_release ); } );
        }
        EXPECT_TRUE( wait_for( [&] { return probed.load( std::memory_order_acquire ) == probes; }, std::chrono::seconds{ 2 } ) )
            << probes - probed.load() << " of " << probes << " short tasks stayed queued behind " << blockers << " blocked task(s) despite idle workers";
    }
} // anonymous namespace

// A long-running task must not hold back work fired after it while other
// workers sit idle.
TEST( SweatShopStress, IdleWorkerRunsWorkFiredBehindABlockedTask )
{
    shop const probe_shop;
    if ( worker_threads( probe_shop ) < 2 )
        GTEST_SKIP() << "needs at least two worker threads";
    probes_complete_while_workers_are_blocked( 1, 3 );
}

// Same with all but one worker blocked: the remaining worker has to be found.
TEST( SweatShopStress, LastIdleWorkerRunsWorkFiredBehindBlockedTasks )
{
    shop const probe_shop;
    auto const workers{ worker_threads( probe_shop ) };
    if ( workers < 2 )
        GTEST_SKIP() << "needs at least two worker threads";
    probes_complete_while_workers_are_blocked( workers - 1, 3 );
}

namespace
{
    // Whether fire_and_forget() queued the work.
    template <typename Shop, typename Work>
    bool fire_reporting( Shop & work_shop, Work && work )
    {
        return work_shop.fire_and_forget( std::forward<Work>( work ) );
    }

    // Workers held busy by tasks that block until released, one at a time (each
    // fired only after the previous one started, so every task holds a distinct
    // worker). The destructor releases them and waits for them to finish.
    class held_workers
    {
    public:
        explicit held_workers( shop & work_shop ) noexcept : shop_{ work_shop } {}
        held_workers( held_workers const & ) = delete;
        ~held_workers()
        {
            release();
            while ( finished_.load( std::memory_order_acquire ) != fired_ )
                std::this_thread::yield();
        }

        // Fires one more blocking task, without waiting for it to start. Only a
        // task that was queued is counted (the destructor waits for each
        // counted one to finish); returns false if the shop did not take it.
        [[ nodiscard ]] bool fire_one() { return fire_one( []() noexcept {} ); }

        // The same, and the task calls first() before it blocks.
        template <typename First>
        [[ nodiscard ]] bool fire_one( First first )
        {
            auto const fired{ fire_reporting( shop_, [ this, first ]() noexcept { block( first ); } ) };
            fired_ += fired;
            return fired;
        }

        // The same with submit_raw() instead of fire_and_forget().
        [[ nodiscard ]] bool submit_one_raw() noexcept
        {
            auto const queued{ shop_.submit_raw<&block_raw>( this ) };
            fired_ += queued;
            return queued;
        }

        // Returns the number of workers that were held; below count if one of
        // the tasks was not queued or did not start.
        unsigned hold( unsigned const count )
        {
            for ( auto i{ 0u }; i < count; ++i )
            {
                auto const started_before{ started_.load( std::memory_order_acquire ) };
                if ( !fire_one() )
                    return i;
                if ( !wait_for( [ & ] { return started_.load( std::memory_order_acquire ) != started_before; }, std::chrono::seconds{ 2 } ) )
                    return i;
            }
            return count;
        }

        unsigned started() const noexcept { return started_.load( std::memory_order_acquire ); }

        void release() noexcept
        {
            released_.store( true, std::memory_order_release );
            released_.notify_all();
        }

    private:
        template <typename First>
        void block( First const & first ) noexcept
        {
            started_.fetch_add( 1, std::memory_order_release );
            first();
            released_.wait( false, std::memory_order_acquire );
            finished_.fetch_add( 1, std::memory_order_release );
        }
        static void block_raw( void * const p_this ) noexcept { static_cast<held_workers *>( p_this )->block( []() noexcept {} ); }

    private:
        shop &                shop_    ;
        unsigned              fired_   { 0     };
        std::atomic<unsigned> started_ { 0     };
        std::atomic<unsigned> finished_{ 0     };
        std::atomic<bool    > released_{ false };
    }; // class held_workers
} // anonymous namespace

// With half of the workers held (one at a time) and the pool asleep, a blocker
// and a probe fired back to back: wherever in the pool they land (possibly the
// same worker, which then runs the blocker first) the probe has to find an idle
// worker, which has to be woken since all of them sleep.
TEST( SweatShopStress, ProbeFiredAfterABlockerRunsWhileHalfThePoolIsHeld )
{
    std::atomic<unsigned> probed{ 0 }; // outlives the shop: a stranded probe still runs at its shutdown
    shop work_shop;
    auto const workers{ worker_threads( work_shop ) };
    auto const held   { ( workers + 1 ) / 2 };
    if ( held + 1 >= workers )
        GTEST_SKIP() << "needs at least four worker threads";
    for ( auto round{ 0u }; round < 20; ++round )
    {
        held_workers first_half{ work_shop };
        ASSERT_EQ( first_half.hold( held ), held ) << "of " << workers << " workers";
        std::this_thread::sleep_for( std::chrono::milliseconds{ 50 } ); // the rest of the pool falls asleep

        held_workers blocker{ work_shop };
        ASSERT_TRUE( blocker.fire_one() ); // not waiting for it to start: the probe is queued right behind it
        work_shop.fire_and_forget( [ & ]() noexcept { probed.fetch_add( 1, std::memory_order_release ); } );
        EXPECT_TRUE( spin_for( [ & ] { return probed.load( std::memory_order_acquire ) == round + 1; }, std::chrono::seconds{ 2 } ) ) << "round " << round;
    }
}

// The same, but with a single worker left free and fired work arriving while it
// finishes the previous item: the worker that is just finishing must not look
// busy to the producer while also missing the item that was queued.
TEST( SweatShopStress, ProbeFiredWhileTheLastFreeWorkerFinishesAnItemIsNotStranded )
{
    std::atomic<unsigned> done{ 0 }; // outlives the shop (see above)
    shop work_shop;
    auto const workers{ worker_threads( work_shop ) };
    if ( workers < 2 )
        GTEST_SKIP() << "needs at least two worker threads";
    held_workers held{ work_shop };
    ASSERT_EQ( held.hold( workers - 1 ), workers - 1 ) << "of " << workers << " workers";
    for ( auto i{ 0u }; i < 4000; ++i )
    {
        work_shop.fire_and_forget( [ & ]() noexcept { done.fetch_add( 1, std::memory_order_release ); } );
        work_shop.fire_and_forget( [ & ]() noexcept { done.fetch_add( 1, std::memory_order_release ); } );
        ASSERT_TRUE( spin_for( [ & ] { return done.load( std::memory_order_acquire ) == 2 * ( i + 1 ); }, std::chrono::seconds{ 2 } ) )
            << "iteration " << i << ": " << 2 * ( i + 1 ) - done.load() << " items stayed queued";
    }
}

// The pool queues all work fired while every worker is held, without a limit per
// worker that would make it refuse items, and runs the work once the workers are
// free again.
TEST( SweatShopStress, WorkFiredWhileEveryWorkerIsHeldIsAccepted )
{
    std::atomic<unsigned> done{ 0 }; // outlives the shop (see above)
    shop work_shop;
    auto const workers{ worker_threads( work_shop ) };
    if ( workers < 2 )
        GTEST_SKIP() << "needs at least two worker threads";
    auto constexpr items{ 100'000u };
    unsigned refused{ 0 };
    {
        held_workers held{ work_shop };
        ASSERT_EQ( held.hold( workers ), workers ) << "of " << workers << " workers";
        for ( auto i{ 0u }; i < items; ++i )
            refused += !fire_reporting( work_shop, [ & ]() noexcept { done.fetch_add( 1, std::memory_order_release ); } );
    }
    EXPECT_EQ( refused, 0u ) << "of " << items << " items fired while " << workers << " workers were held";
    EXPECT_TRUE( spin_for( [ & ] { return done.load( std::memory_order_acquire ) == items - refused; }, std::chrono::seconds{ 30 } ) )
        << items - refused - done.load() << " accepted items did not run";
}

// A burst fired at a sleeping pool: every item of it may land on the same
// worker, which is signalled but still waking up when the rest of the burst
// arrives, so no worker looks busy to the producer and nobody else is woken
// by the fire calls. The worker that wakes up has to wake others for the items
// queued behind the one it takes. Each item here waits until all items of its
// burst have started, so a burst ends only if as many workers run it at once.
// A few rounds may miss, because a busy machine can delay the wake of a worker.
// A pool that loses the wake-up misses every round.
TEST( SweatShopStress, ABurstFiredAtASleepingPoolRunsOnSeveralWorkers )
{
    constexpr unsigned burst { 3  };
    constexpr unsigned rounds{ 20 };
    std::atomic<unsigned> started { 0     }; // outlive the shop (see above)
    std::atomic<unsigned> finished{ 0     };
    std::atomic<bool    > give_up { false };
    shop work_shop;
    struct give_up_guard
    {
        std::atomic<bool> & flag;
        ~give_up_guard() { flag.store( true, std::memory_order_release ); }
    } const guard{ give_up };
    if ( worker_threads( work_shop ) < burst )
        GTEST_SKIP() << "needs at least " << burst << " worker threads";
    unsigned    missed{ 0 };
    std::string misses;
    for ( auto round{ 0u }; round < rounds; ++round )
    {
        std::this_thread::sleep_for( std::chrono::milliseconds{ 50 } ); // the pool falls asleep
        auto const everyone{ burst * ( round + 1 ) };
        for ( auto i{ 0u }; i < burst; ++i )
        {
            work_shop.fire_and_forget( [ &, everyone ]() noexcept
            {
                started.fetch_add( 1, std::memory_order_acq_rel );
                while ( ( started.load( std::memory_order_acquire ) < everyone ) && !give_up.load( std::memory_order_acquire ) )
                    std::this_thread::yield();
                finished.fetch_add( 1, std::memory_order_release );
            } );
        }
        auto const together{ spin_for( [ & ] { return started.load( std::memory_order_acquire ) == everyone; }, std::chrono::seconds{ 2 } ) };
        auto const at_once { started.load( std::memory_order_acquire ) - ( everyone - burst ) };
        if ( !together )
        {
            ++missed;
            give_up.store( true, std::memory_order_release );
            misses += " round " + std::to_string( round ) + ": " + std::to_string( at_once ) + " of " + std::to_string( burst ) + " at once;";
        }
        ASSERT_TRUE( spin_for( [ & ] { return finished.load( std::memory_order_acquire ) == everyone; }, stress_deadline ) ) << "round " << round;
        give_up.store( false, std::memory_order_release );
    }
    // A pool that does not wake the workers of a burst misses nearly every round;
    // a busy machine delays the wake of one worker now and then.
    EXPECT_LE( missed, rounds / 4 ) << "of " << rounds << " bursts did not run on " << burst << " workers at once:" << misses;
}

#ifdef PSI_SWEATER_HAS_WORKER_INIT_HOOK // the generic pool
// A burst with an item for each free worker, fired at a sleeping pool in which
// some workers are busy. The pool wakes workers along a tree over their indices,
// and a busy worker does not pass the wake on, so the tree alone does not reach
// every free worker. All items block, so an item that waits behind another
// one starts only if a worker is woken for it. The busy workers are the first
// ones. With half of the pool busy, none of the others is above another one in
// the tree, and in a pool of 11 or more workers there are more items than the
// worker that has the burst wakes workers for, so that those have to go on.
TEST( SweatShopStress, ABurstFiredPastBusyWorkersRunsOnAllTheOthers )
{
    shop work_shop;
    auto const workers{ worker_threads( work_shop ) };
    if ( workers < 5 )
        GTEST_SKIP() << "needs at least 5 worker threads";
    for ( auto const busy : { 2u, workers / 2 } )
    {
        for ( auto round{ 0u }; round < 10; ++round )
        {
            std::this_thread::sleep_for( std::chrono::milliseconds{ 50 } ); // the pool falls asleep
            held_workers held{ work_shop };
            ASSERT_EQ( held.hold( busy ), busy ) << "of " << workers << " workers";
            std::this_thread::sleep_for( std::chrono::milliseconds{ 50 } ); // and those woken along with the busy ones, too
            for ( auto i{ busy }; i < workers; ++i )
                ASSERT_TRUE( held.fire_one() );
            ASSERT_TRUE( wait_for( [ & ] { return held.started() == workers; }, std::chrono::seconds{ 2 } ) )
                << workers - held.started() << " of " << workers - busy << " items wait although as many workers are free, " << busy << " busy, round " << round;
        }
    }
}

// A call that a worker queues with submit_raw() wakes nobody. A worker that is
// woken for a fired item takes any queued item, so it can take such a call
// instead, and then has to wake another worker for the fired item. Here a busy
// worker has queued raw calls, all items block, and there is a free worker for
// each of them, so every fired item has to start.
TEST( SweatShopStress, ItemsFiredPastQueuedRawCallsAllStart )
{
    constexpr unsigned raw_calls{ 3 };
    constexpr unsigned burst    { 2 };

    shop work_shop;
    auto const workers{ worker_threads( work_shop ) };
    if ( workers < 1 + raw_calls + burst )
        GTEST_SKIP() << "needs at least " << 1 + raw_calls + burst << " worker threads";
    auto const busy{ std::min( workers / 2, workers - raw_calls - burst ) };
    for ( auto round{ 0u }; round < 30; ++round )
    {
        std::this_thread::sleep_for( std::chrono::milliseconds{ 20 } ); // the pool falls asleep
        std::atomic<bool> queue_now{ false };
        std::atomic<bool> queued   { false };

        held_workers raw  { work_shop };
        held_workers held { work_shop };
        held_workers fired{ work_shop };
        ASSERT_TRUE( held.fire_one( [ & ]() noexcept
        {
            queue_now.wait( false, std::memory_order_acquire );
            for ( auto i{ 0u }; i < raw_calls; ++i )
                EXPECT_TRUE( raw.submit_one_raw() );
            queued.store( true, std::memory_order_release );
        } ) );
        EXPECT_TRUE( spin_for( [ & ] { return held.started() == 1; }, stress_deadline ) );
        EXPECT_EQ( held.hold( busy - 1 ), busy - 1 ) << "of " << workers << " workers";
        std::this_thread::sleep_for( std::chrono::milliseconds{ 20 } ); // and those woken along with the busy ones, too
        queue_now.store( true, std::memory_order_release );
        queue_now.notify_one();
        ASSERT_TRUE( spin_for( [ & ] { return queued.load( std::memory_order_acquire ); }, stress_deadline ) );
        for ( auto i{ 0u }; i < burst; ++i )
            ASSERT_TRUE( fired.fire_one() );
        ASSERT_TRUE( wait_for( [ & ] { return fired.started() == burst; }, std::chrono::seconds{ 2 } ) )
            << burst - fired.started() << " of " << burst << " fired items wait beside free workers, " << raw.started() << " of " << raw_calls << " raw calls started, round " << round;
    }
}

// Many more threads than CPUs queue work for one worker, so most of them wait for
// its lock. While all that waited wrote to the lock, ThreadSanitizer kept the
// thread that held it from releasing it, for minutes.
TEST( SweatShopStress, ManyThreadsFireAtOneWorker )
{
    constexpr std::size_t firing_threads  { 80 };
    constexpr std::size_t items_per_thread{ 300 };
    std::atomic<std::size_t> completed{ 0 };
    shop work_shop;
    work_shop.set_max_allowed_threads( 1 );
    {
        std::vector<std::jthread> threads;
        threads.reserve( firing_threads );
        for ( std::size_t thread{ 0 }; thread < firing_threads; ++thread )
        {
            threads.emplace_back( [ & ]
            {
                for ( std::size_t item{ 0 }; item < items_per_thread; ++item )
                    EXPECT_TRUE( work_shop.fire_and_forget( [ & ]() noexcept { completed.fetch_add( 1, std::memory_order_relaxed ); } ) );
            } );
        }
    }
    EXPECT_TRUE( wait_until_idle( stress_deadline ) );
    EXPECT_EQ( completed.load(), firing_threads * items_per_thread );
}

#ifdef NDEBUG // else the pool asserts that there are as many CPUs
// The most workers that a CPU count of 8 bits can hold (ARM, Apple). With
// PSI_SWEATER_USE_CALLER_THREAD=0 the spread then has 256 participants.
TEST( SweatShopStress, ASpreadWith255WorkersRunsEveryIteration )
{
    constexpr std::uint32_t iterations{ 10000 };
    std::atomic<std::uint32_t> ran{ 0 };
    shop work_shop;
    work_shop.set_max_allowed_threads( 255 );
    work_shop.spread_the_sweat( iterations, [ & ]( std::uint32_t const begin, std::uint32_t const end ) noexcept { ran.fetch_add( end - begin, std::memory_order_relaxed ); } );
    EXPECT_EQ( ran.load( std::memory_order_relaxed ), iterations );
}
#endif // NDEBUG
#endif // the generic pool

#if SWEATER_TEST_HOOKS_WORKERS
// The threads of a new pool start one after the other, and a burst fired
// meanwhile can land on a worker whose thread has not started yet. When it
// starts, it has to wake a worker for each item behind the one it takes. Here
// the burst goes to the first worker, only the last two are ready (and asleep),
// and the thread start of the others lasts until the end of the test.
TEST( SweatShopStress, ABurstFiredAtAWorkerThatHasNotStartedRunsOnSeveralWorkers )
{
    constexpr unsigned burst{ 3 }; // as many items as the pool queues on one worker before it looks for another
    unsigned const workers{ [] { shop const probe_shop; return worker_threads( probe_shop ); }() };
    if ( workers < burst )
        GTEST_SKIP() << "needs at least " << burst << " worker threads";
    struct all_start_on_exit { ~all_start_on_exit() { delayed_start::first = false; delayed_start::others_below = 0; } };
    delayed_start::first        = true;
    delayed_start::others_below = workers - ( burst - 1 );
    shop work_shop;
    held_workers held{ work_shop };
    all_start_on_exit const guard{};
    std::this_thread::sleep_for( std::chrono::milliseconds{ 50 } ); // the last two fall asleep
    for ( auto i{ 0u }; i < burst; ++i )
        ASSERT_TRUE( held.fire_one() );
    delayed_start::first = false;
    EXPECT_TRUE( wait_for( [ & ] { return held.started() == burst; }, std::chrono::seconds{ 2 } ) )
        << burst - held.started() << " of " << burst << " items wait although as many workers are asleep";
}

// A burst of empty items is over at about the time when the first of the workers
// that are woken for it is awake. So the worker that has the burst wakes a few
// workers, and those wake others only if there still is something to do. Some
// rounds may wake the whole pool. A pool that wakes a worker for each item, whether
// or not it still waits, does so in nearly every round. Beside other programs that
// keep the CPUs busy every pool does: a worker that is woken waits for a CPU, the
// items queued on it wait too, and more workers are woken for them. So a round
// counts only while few other threads run. ThreadSanitizer makes the items so slow
// that the burst often lasts until all workers are awake: with it the test looks
// for data races only.
namespace
{
    // How many threads run or wait for a CPU on the machine besides the calling
    // one. 0 where the system does not tell (all but Linux).
    unsigned other_running_threads()
    {
        std::ifstream file        { "/proc/loadavg" }; // three averages, then running/all
        double        average[ 3 ];
        unsigned      running     { 1 };
        file >> average[ 0 ] >> average[ 1 ] >> average[ 2 ] >> running;
        return file ? running - 1 : 0;
    }
} // anonymous namespace

TEST( SweatShopStress, ABurstOfEmptyItemsDoesNotWakeTheWholePool )
{
    constexpr unsigned rounds   { 20 };
    constexpr unsigned most_busy{ 80 };
    std::atomic<unsigned> done{ 0 }; // outlives the shop (see above)
    shop work_shop;
    auto const workers{ worker_threads( work_shop ) };
    if ( ( workers < 10 ) || ( workers > 64 ) )
        GTEST_SKIP() << "needs 10 to 64 worker threads";
    auto const  burst   { 2 * workers };
    unsigned    woke_all{ 0           };
    unsigned    busy    { 0           };
    std::string woken;
    for ( auto round{ 1u }; round <= rounds; )
    {
        std::this_thread::sleep_for( std::chrono::milliseconds{ 20 } ); // the pool falls asleep
        if ( !test::thread_sanitizer && ( other_running_threads() > workers / 4 ) )
        {
            if ( ++busy > most_busy )
                GTEST_SKIP() << "other programs keep the CPUs busy";
            continue;
        }
        woken_workers::seen.store( 0, std::memory_order_relaxed );
        for ( auto i{ 0u }; i < burst; ++i )
            work_shop.fire_and_forget( [ & ]() noexcept { done.fetch_add( 1, std::memory_order_release ); } );
        ASSERT_TRUE( spin_for( [ & ] { return done.load( std::memory_order_acquire ) == round * burst; }, stress_deadline ) ) << "round " << round;
        std::this_thread::sleep_for( std::chrono::milliseconds{ 20 } ); // all that were woken are awake
        auto const count{ static_cast<unsigned>( std::popcount( woken_workers::seen.load( std::memory_order_relaxed ) ) ) };
        woke_all += ( count == workers );
        woken    += ' ' + std::to_string( count );
        ++round;
    }
    if ( !test::thread_sanitizer )
    {
        EXPECT_LE( woke_all, rounds * 3 / 4 ) << "of " << rounds << " bursts woke all " << workers << " workers; woken:" << woken;
    }
}
#endif // SWEATER_TEST_HOOKS_WORKERS

// The same cases with the whole process on one CPU, where the pool is sized
// for a parallelism of one.
SWEATER_TEST_EVERY_CASE_WITH_ONE_CPU( SweatShopStress )

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
