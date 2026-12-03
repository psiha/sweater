//==============================================================================
// Adversarial/stress coverage for psi::sweater::shop's own dispatch/thread-pool
// machinery -- sweater_smoke_test only exercises three single-shot basic-usage
// cases (sum/future/fire-and-forget) and says nothing about shutdown races,
// concurrent-producer contention, or the actual (process-wide, not per-shop)
// semantics of in_flight_count()/wait_until_idle(). See README.md's Testing
// section ("Known gap") for the origin of this file.
//==============================================================================

#include <psi/sweater/sweater.hpp>

#include "affinity_relaunch.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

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
// full drain (true for the generic/Linux worker-pool backend, whose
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
// backend.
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

    ASSERT_TRUE( wait_until_idle( stress_deadline ) ) << "sweat_shop work did not drain within the stress deadline";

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
    // wait_until_idle() must NOT succeed while it's still parked.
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

namespace
{
    template <typename Predicate>
    bool wait_for( Predicate const & predicate, std::chrono::steady_clock::duration const timeout )
    {
        auto const deadline{ std::chrono::steady_clock::now() + timeout };
        while ( !predicate() )
        {
            if ( std::chrono::steady_clock::now() >= deadline )
                return false;
            std::this_thread::sleep_for( std::chrono::milliseconds{ 1 } );
        }
        return true;
    }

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
        struct release_guard
        {
            std::atomic<bool> & flag;
            ~release_guard() { flag.store( true, std::memory_order_release ); flag.notify_all(); }
        } const guard{ release };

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

    // The worker threads that execute fire_and_forget work (the generic pool
    // counts the calling thread, which only takes part in spread_the_sweat).
    unsigned fire_workers( shop const & work_shop ) noexcept
    {
#   ifdef PSI_SWEATER_USE_CALLER_THREAD
        unsigned const caller_thread{ PSI_SWEATER_USE_CALLER_THREAD };
#   else
        unsigned const caller_thread{ 0 };
#   endif
        return static_cast<unsigned>( work_shop.number_of_workers() ) - caller_thread;
    }
} // anonymous namespace

// A long-running task must not hold back work fired after it while other
// workers sit idle.
TEST( SweatShopStress, IdleWorkerRunsWorkFiredBehindABlockedTask )
{
    shop const probe_shop;
    if ( fire_workers( probe_shop ) < 2 )
        GTEST_SKIP() << "needs at least two worker threads";
    probes_complete_while_workers_are_blocked( 1, 3 );
}

// Same with all but one worker blocked: the remaining worker has to be found.
TEST( SweatShopStress, LastIdleWorkerRunsWorkFiredBehindBlockedTasks )
{
    shop const probe_shop;
    auto const workers{ fire_workers( probe_shop ) };
    if ( workers < 2 )
        GTEST_SKIP() << "needs at least two worker threads";
    probes_complete_while_workers_are_blocked( workers - 1, 3 );
}

namespace
{
    // Whether fire_and_forget() queued the work. Some backends return nothing:
    // theirs cannot refuse it.
    template <typename Shop, typename Work>
    bool fire_reporting( Shop & work_shop, Work && work )
    {
        if constexpr ( std::is_void_v<decltype( work_shop.fire_and_forget( std::forward<Work>( work ) ) )> )
        {
            work_shop.fire_and_forget( std::forward<Work>( work ) );
            return true;
        }
        else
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
        [[ nodiscard ]] bool fire_one()
        {
            auto const fired
            {
                fire_reporting( shop_, [ this ]() noexcept
                {
                    started_.fetch_add( 1, std::memory_order_release );
                    released_.wait( false, std::memory_order_acquire );
                    finished_.fetch_add( 1, std::memory_order_release );
                } )
            };
            if ( fired )
                ++fired_;
            return fired;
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

        void release() noexcept
        {
            released_.store( true, std::memory_order_release );
            released_.notify_all();
        }

    private:
        shop &                shop_    ;
        unsigned              fired_   { 0     };
        std::atomic<unsigned> started_ { 0     };
        std::atomic<unsigned> finished_{ 0     };
        std::atomic<bool    > released_{ false };
    }; // class held_workers

    template <typename Predicate>
    bool spin_for( Predicate const & predicate, std::chrono::steady_clock::duration const timeout )
    {
        auto const deadline{ std::chrono::steady_clock::now() + timeout };
        while ( !predicate() )
        {
            if ( std::chrono::steady_clock::now() >= deadline )
                return false;
            std::this_thread::yield();
        }
        return true;
    }
} // anonymous namespace

// With half of the workers held (one at a time) and the pool asleep, a blocker
// and a probe fired back to back: wherever in the pool they land (possibly the
// same worker, which then runs the blocker first) the probe has to find an idle
// worker, which has to be woken since all of them sleep.
TEST( SweatShopStress, ProbeFiredAfterABlockerRunsWhileHalfThePoolIsHeld )
{
    std::atomic<unsigned> probed{ 0 }; // outlives the shop: a stranded probe still runs at its shutdown
    shop work_shop;
    auto const workers{ fire_workers( work_shop ) };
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
    auto const workers{ fire_workers( work_shop ) };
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
    auto const workers{ fire_workers( work_shop ) };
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
// One round in twenty may miss: if the fire calls are delayed until the first
// worker is awake, the generic pool wakes the others along a tree over the
// worker indices, which in a pool of three workers can reach only two of them.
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
    if ( fire_workers( work_shop ) < burst )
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
    EXPECT_LE( missed, 1u ) << "of " << rounds << " bursts did not run on " << burst << " workers at once:" << misses;
}

// The same cases with the whole process on one CPU, where the pool is sized
// for a parallelism of one.
#if defined( __linux__ ) || defined( _WIN32 )
TEST( SweatShopStress, EveryCaseWithOneCpu )
{
    if ( test::restricted_cpus() )
        GTEST_SKIP() << "this is the restricted child";
    if ( test::available_cpu_count() < 1 )
        GTEST_SKIP() << "the affinity mask of the process cannot be read";
    EXPECT_TRUE( test::run_under_affinity( 1, "SweatShopStress.*-SweatShopStress.EveryCaseWithOneCpu" ) );
}
#endif

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
