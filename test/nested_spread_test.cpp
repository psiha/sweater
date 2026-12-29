//==============================================================================
// spread_the_sweat called while the generic pool already has work: from inside
// work running on one of its workers (a recursive spread), and from outside
// while every worker is taken. In both cases the caller must make progress by
// itself (it can never wait for work queued behind the very workers that are
// busy), free workers must join in, and every iteration must run exactly once.
//
// The generic pool is exercised directly: the OS-provided pools have a
// different (kernel-managed) threading model and nothing here applies to them.
//==============================================================================

#include <psi/sweater/impls/generic.hpp>

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

//------------------------------------------------------------------------------
namespace psi::sweater::generic
{
//------------------------------------------------------------------------------

// Where the shop's events are weak symbols (see generic.cpp), the tests
// override some of them to count what the shop did.
#if PSI_SWEATER_HAS_WORKER_INIT_HOOK
#   define SWEATER_TEST_OVERRIDES_EVENTS 1
namespace test_events
{
    std::atomic<std::uint64_t> spreads_without_slot{ 0 };
    std::atomic<std::uint64_t> worker_wakes        { 0 };

    // How often this thread asked for workers for a spread it takes part in,
    // and how many it asked for the last time.
    constinit thread_local std::uint64_t          invites_sent   { 0 };
    constinit thread_local hardware_concurrency_t workers_invited{ 0 };
    // invites_sent when this worker took the item that it runs.
    constinit thread_local std::uint64_t          invites_sent_before_item{ 0 };
    // While set, a thread that asks for workers for a spread first waits for
    // it to be cleared (for hold_for at most), unless it is let through.
    std::atomic<bool>           hold_inviters{ false };
    constinit thread_local bool let_through  { false };
    std::atomic<unsigned>       held         { 0     }; // threads held up right now
    constexpr auto              hold_for     { std::chrono::milliseconds{ 300 } };
    // What this thread's last spread decided about claiming in larger steps
    // while alone.
    constinit thread_local bool larger_claims_decided{ false };
    constinit thread_local bool larger_claims        { false };
    // Chunks of nested spreads that a waiting caller joined, on this thread.
    constinit thread_local std::uint64_t leapfrogs{ 0 };
    // Workers that found nothing to do and wait for a signal.
    std::atomic<int> asleep{ 0 };
    // While set, a worker that was woken goes no further (it is not idle any
    // more, but wakes nobody yet).
    std::atomic<bool> hold_woken{ false };
    // Where a worker that took an item, or is about to join a spread by an
    // invite or a ticket, stops (while the pointer is not null).
    struct entry_stops
    {
        virtual void item_taken   (              ) noexcept {}
        virtual void before_enters( bool invited ) noexcept = 0;
    protected:
        ~entry_stops() = default;
    }; // struct entry_stops
    std::atomic<entry_stops *> stops{ nullptr };
} // namespace test_events
// By their qualified names, so that each has to be one that the header declares.
void events::spread_leapfrog    (                                         ) noexcept { ++test_events::leapfrogs; }

void events::alone_claims_decided( std::chrono::nanoseconds /*alone_for*/, bool const larger_claims ) noexcept
{
    test_events::larger_claims_decided = true;
    test_events::larger_claims         = larger_claims;
}
void events::spread_without_slot( std::uint32_t          /*iterations*/   ) noexcept { test_events::spreads_without_slot.fetch_add( 1, std::memory_order_relaxed ); }
void events::worker_sleep_begin ( hardware_concurrency_t /*worker_index*/ ) noexcept { test_events::asleep              .fetch_add( 1, std::memory_order_acq_rel ); }
void events::worker_sleep_end   ( hardware_concurrency_t /*worker_index*/ ) noexcept
{
    test_events::asleep      .fetch_sub( 1, std::memory_order_acq_rel );
    test_events::worker_wakes.fetch_add( 1, std::memory_order_relaxed );
    test::wait_for( [] { return !test_events::hold_woken.load( std::memory_order_acquire ); } );
}
void events::worker_work_begin  ( hardware_concurrency_t /*worker_index*/ ) noexcept
{
    test_events::invites_sent_before_item = test_events::invites_sent;
    if ( auto * const stops{ test_events::stops.load( std::memory_order_acquire ) } )
        stops->item_taken();
}
void events::spread_entry_enters( bool const invited                      ) noexcept
{
    if ( auto * const stops{ test_events::stops.load( std::memory_order_acquire ) } )
        stops->before_enters( invited );
}
void events::spread_invite      ( hardware_concurrency_t workers          ) noexcept
{
    ++test_events::invites_sent;
    test_events::workers_invited = workers;
    if ( test_events::let_through || !test_events::hold_inviters.load( std::memory_order_acquire ) )
        return;
    test_events::held.fetch_add( 1, std::memory_order_acq_rel );
    auto const deadline{ std::chrono::steady_clock::now() + test_events::hold_for };
    while ( test_events::hold_inviters.load( std::memory_order_acquire ) && ( std::chrono::steady_clock::now() < deadline ) )
        std::this_thread::sleep_for( std::chrono::microseconds{ 100 } );
    test_events::held.fetch_sub( 1, std::memory_order_acq_rel );
}
#else
#   define SWEATER_TEST_OVERRIDES_EVENTS 0
#endif

namespace
{
    using steady = std::chrono::steady_clock;
    using test::wait_for;
    using test::settles;
    using test::worker_threads;

    // The threads that can take part in a spread whose caller is not a worker.
    // number_of_workers() counts that caller only where
    // PSI_SWEATER_USE_CALLER_THREAD is set.
    std::uint32_t spreading_threads( shop const & work_shop ) noexcept { return worker_threads( work_shop ) + 1; }

    // Counts how often each iteration of a spread was run.
    class iteration_counts
    {
    public:
        explicit iteration_counts( std::uint32_t const iterations ) : counts_{ std::make_unique<std::atomic<std::uint32_t>[]>( iterations ) }, size_{ iterations } {}

        void ran( std::uint32_t const start, std::uint32_t const end ) noexcept
        {
            for ( auto i{ start }; i < end; ++i )
                counts_[ i ].fetch_add( 1, std::memory_order_relaxed );
        }

        std::uint32_t not_run_exactly_once() const noexcept
        {
            std::uint32_t wrong{ 0 };
            for ( std::uint32_t i{ 0 }; i < size_; ++i )
                wrong += ( counts_[ i ].load( std::memory_order_relaxed ) != 1 );
            return wrong;
        }

    private:
        std::unique_ptr<std::atomic<std::uint32_t>[]> counts_;
        std::uint32_t                                 size_  ;
    }; // class iteration_counts

    class thread_set
    {
    public:
        void add_current() noexcept
        {
            std::scoped_lock const lock{ mutex_ };
            threads_.insert( std::this_thread::get_id() );
            size_.store( static_cast<unsigned>( threads_.size() ), std::memory_order_release );
        }
        unsigned size() const noexcept { return size_.load( std::memory_order_acquire ); }
        bool     only( std::thread::id const thread ) const
        {
            std::scoped_lock const lock{ mutex_ };
            return ( threads_.size() == 1 ) && ( *threads_.begin() == thread );
        }

    private:
        mutable std::mutex        mutex_  ;
        std::set<std::thread::id> threads_;
        std::atomic<unsigned>     size_{ 0 };
    }; // class thread_set

    // Takes every thread of the pool - its workers and the calling thread -
    // except for spare_workers of the workers, with one iteration each of an
    // outer spread, all of them held until told otherwise. Then runs on_worker
    // on one of the held workers and on_outsider on a thread that is not part
    // of the pool, and lets go once both are done.
    //
    // The outer spread does not promise a thread per iteration (a worker may
    // go back to sleep while a chunk it could have taken is still queued behind
    // a held one), so an attempt that does not get every thread is given up
    // and repeated.
    enum class attempt { done, pool_not_taken, failed };

    template <typename OnWorker, typename OnOutsider>
    attempt try_with_workers_taken( shop & work_shop, std::uint32_t const spare_workers, OnWorker const & on_worker, OnOutsider const & on_outsider )
    {
        auto const everyone    { spreading_threads( work_shop ) - spare_workers };
        auto const outer_caller{ std::this_thread::get_id() };
        enum : int { undecided, taken, given_up };
        std::atomic<std::uint32_t> held         { 0         };
        std::atomic<bool         > shared_thread{ false     };
        std::atomic<int          > pool         { undecided };
        std::atomic<bool         > worker_picked{ false     };
        std::atomic<bool         > worker_done  { false     };
        std::atomic<bool         > outsider_done{ false     };
        std::atomic<bool         > failed       { false     };

        std::thread outsider
        {
            [&]
            {
                auto const everyone_held{ wait_for( [&] { return held.load( std::memory_order_acquire ) == everyone; }, std::chrono::milliseconds{ 500 } ) };
                if ( everyone_held && !shared_thread.load( std::memory_order_acquire ) )
                {
                    pool.store( taken, std::memory_order_release );
                    on_outsider();
                    outsider_done.store( true, std::memory_order_release );
                }
                else
                {
                    pool.store( given_up, std::memory_order_release );
                }
            }
        };

        work_shop.spread_the_sweat
        (
            everyone,
            [&]( std::uint32_t const start, std::uint32_t const end ) noexcept
            {
                if ( ( end - start ) != 1 )
                    shared_thread.store( true, std::memory_order_release );
                held.fetch_add( end - start, std::memory_order_release );
                if ( !wait_for( [&] { return pool.load( std::memory_order_acquire ) != undecided; } ) )
                    failed.store( true, std::memory_order_release );
                if ( pool.load( std::memory_order_acquire ) != taken )
                    return;
                if ( ( std::this_thread::get_id() != outer_caller ) && !worker_picked.exchange( true, std::memory_order_acq_rel ) )
                {
                    on_worker();
                    worker_done.store( true, std::memory_order_release );
                }
                auto const both_done{ [&] { return worker_done.load( std::memory_order_acquire ) && outsider_done.load( std::memory_order_acquire ); } };
                if ( !wait_for( [&] { return both_done() || failed.load( std::memory_order_acquire ); } ) )
                    failed.store( true, std::memory_order_release );
            }
        );
        outsider.join();
        if ( failed.load( std::memory_order_acquire ) )
            return attempt::failed;
        return ( pool.load( std::memory_order_acquire ) == taken ) ? attempt::done : attempt::pool_not_taken;
    }

    // False if the pool could not be taken at all or something did not finish
    // in time.
    // How often the pool could not be taken at the first attempt (printed at
    // the end of a run).
    std::atomic<unsigned> repeated_attempts{ 0 };

    template <typename OnWorker, typename OnOutsider>
    bool with_workers_taken( shop & work_shop, std::uint32_t const spare_workers, OnWorker const & on_worker, OnOutsider const & on_outsider )
    {
        for ( auto tries{ 0 }; tries < 100; ++tries )
        {
            if ( !settles( work_shop ) )
                return false;
            auto const result{ try_with_workers_taken( work_shop, spare_workers, on_worker, on_outsider ) };
            if ( result != attempt::pool_not_taken )
                return result == attempt::done;
            repeated_attempts.fetch_add( 1, std::memory_order_relaxed );
        }
        return false;
    }

    template <typename OnWorker, typename OnOutsider>
    bool with_every_worker_taken( shop & work_shop, OnWorker const & on_worker, OnOutsider const & on_outsider )
    {
        return with_workers_taken( work_shop, 0, on_worker, on_outsider );
    }

    class repeated_attempts_report : public ::testing::Environment
    {
        void TearDown() override { std::printf( "attempts at taking the pool that had to be repeated: %u\n", repeated_attempts.load() ); }
    }; // class repeated_attempts_report
    [[ maybe_unused ]] auto const * const report{ ::testing::AddGlobalTestEnvironment( new repeated_attempts_report ) };

    // One spread, from a frame of its own: the caller's state of the spread is
    // at the same address every time it is called from the same frame.
    BOOST_NOINLINE
    void spread_once( shop & work_shop, std::uint32_t const iterations, std::atomic<std::uint32_t> & ran, std::atomic<bool> const & returned, std::atomic<std::uint32_t> & after_return ) noexcept
    {
        work_shop.spread_the_sweat( iterations, [&]( std::uint32_t const start, std::uint32_t const end ) noexcept
        {
            if ( returned.load( std::memory_order_acquire ) )
                after_return.fetch_add( 1, std::memory_order_relaxed );
            ran.fetch_add( end - start, std::memory_order_relaxed );
        } );
    }

    // Overwrites the stack below the caller's frame, where the frames of a
    // spread it just returned from were.
    BOOST_NOINLINE
    void scribble_over_the_stack() noexcept
    {
        volatile unsigned char trap[ 8192 ];
        for ( auto & byte : trap )
            byte = 0xA5;
    }

#if PSI_SWEATER_EXACT_WORKER_SELECTION && PSI_SWEATER_SPIN_BEFORE_SUSPENSION && SWEATER_TEST_OVERRIDES_EVENTS
    // The workers of the shops made while this exists spin until there is work.
    // Declare it before the shop: the workers read the count.
    struct workers_always_spin
    {
        std::uint32_t const spin_count{ std::exchange( shop::worker_spin_count, std::numeric_limits<std::uint32_t>::max() ) };
        ~workers_always_spin() noexcept { shop::worker_spin_count = spin_count; }
    }; // struct workers_always_spin

    // Holds every worker that takes an item, a ticket or an invite of a spread
    // included.
    struct holds_item_takers final : test_events::entry_stops
    {
        std::atomic<bool> release{ false };

        void item_taken   (      ) noexcept override { wait_for( [ this ] { return release.load(); } ); }
        void before_enters( bool ) noexcept override {}
    }; // struct holds_item_takers
#endif // the workers spin

#if PSI_SWEATER_EXACT_WORKER_SELECTION && SWEATER_TEST_OVERRIDES_EVENTS
    // The workers of the shops made while this exists sleep as soon as they
    // find nothing to do. One that spins joins a spread without an invite.
    // Declare it before the shop: the workers read the count.
    struct workers_do_not_spin
    {
#   if PSI_SWEATER_SPIN_BEFORE_SUSPENSION
        std::uint32_t const spin_count{ std::exchange( shop::worker_spin_count, 0 ) };
        ~workers_do_not_spin() noexcept { shop::worker_spin_count = spin_count; }
#   else
        ~workers_do_not_spin() noexcept {} // not trivial: an object of it is not an unused variable
#   endif
    }; // struct workers_do_not_spin

    // Waits until this many workers are asleep and none has woken for a while:
    // one that was signalled, but has not got a core yet, still counts as asleep.
    bool stay_asleep( int const workers )
    {
        auto       wakes{ test_events::worker_wakes.load() };
        auto       since{ steady::now() };
        return wait_for( [ & ]
        {
            auto const now{ steady::now() };
            if ( auto const seen{ test_events::worker_wakes.load() }; ( seen != wakes ) || ( test_events::asleep.load() != workers ) )
            {
                wakes = seen;
                since = now;
            }
            return ( now - since ) >= std::chrono::milliseconds{ 20 };
        } );
    }
#endif // PSI_SWEATER_EXACT_WORKER_SELECTION && SWEATER_TEST_OVERRIDES_EVENTS

    // Runs work on one of the pool's workers and waits for it.
    template <typename Work>
    bool run_on_a_worker( shop & work_shop, Work const & work )
    {
        std::atomic<bool> done{ false };
        work_shop.fire_and_forget( [&]() noexcept { work(); done.store( true, std::memory_order_release ); } );
        return wait_for( [&] { return done.load( std::memory_order_acquire ); } );
    }
} // anonymous namespace

// With a worker to spare, a spread started from inside work running on the pool
// is not run by the calling worker alone.
TEST( NestedSpread, FreeWorkersJoinASpreadStartedFromAWorker )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 2 )
        GTEST_SKIP() << "needs at least two worker threads";

    auto const iterations{ static_cast<std::uint32_t>( work_shop.number_of_workers() ) * 64 };
    for ( auto round{ 0 }; round < 20; ++round )
    {
        iteration_counts counts{ iterations };
        thread_set       threads;
        ASSERT_TRUE( settles( work_shop ) );
        ASSERT_TRUE
        (
            run_on_a_worker( work_shop, [&]() noexcept
            {
                work_shop.spread_the_sweat( iterations, [&]( std::uint32_t const start, std::uint32_t const end ) noexcept
                {
                    threads.add_current();
                    // Hold the first chunks until somebody else turned up, so
                    // that the calling worker cannot simply be done before the
                    // others had a chance to wake.
                    wait_for( [&] { return threads.size() > 1; }, std::chrono::seconds{ 2 } );
                    counts.ran( start, end );
                } );
            } )
        );
        EXPECT_GT( threads.size(), 1u ) << "the calling worker ran the whole spread while the other workers were free";
        EXPECT_EQ( counts.not_run_exactly_once(), 0u );
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// Every thread of the pool spreads at the same moment, from inside an outer
// spread that occupies all of them: nobody may wait for anybody else's queued
// work, and nothing may be run twice or left out.
TEST( NestedSpread, EveryWorkerSpreadingAtOnceCompletes )
{
    shop work_shop;
    auto const everyone  { spreading_threads( work_shop ) };
    auto const iterations{ std::uint32_t{ 1000 } };

    for ( auto round{ 0 }; round < 50; ++round )
    {
        std::vector<iteration_counts> counts;
        counts.reserve( everyone );
        for ( std::uint32_t i{ 0 }; i < everyone; ++i )
            counts.emplace_back( iterations );

        std::atomic<std::uint32_t> at_the_gate{ 0 };
        std::atomic<bool>          finished   { false };
        std::thread spreader
        {
            [&]
            {
                work_shop.spread_the_sweat( everyone, [&]( std::uint32_t const outer_start, std::uint32_t const outer_end ) noexcept
                {
                    // Best effort at making the inner spreads start together.
                    at_the_gate.fetch_add( outer_end - outer_start, std::memory_order_release );
                    wait_for( [&] { return at_the_gate.load( std::memory_order_acquire ) == everyone; }, std::chrono::milliseconds{ 20 } );
                    for ( auto outer{ outer_start }; outer < outer_end; ++outer )
                    {
                        work_shop.spread_the_sweat( iterations, [&, outer]( std::uint32_t const start, std::uint32_t const end ) noexcept
                        {
                            counts[ outer ].ran( start, end );
                        } );
                    }
                } );
                finished.store( true, std::memory_order_release );
            }
        };
        if ( !wait_for( [&] { return finished.load( std::memory_order_acquire ); } ) )
        {
            ADD_FAILURE() << "spreads started from every worker at once did not complete (round " << round << ")";
            std::abort(); // the threads are stuck: nothing to join
        }
        spreader.join();
        for ( std::uint32_t i{ 0 }; i < everyone; ++i )
            ASSERT_EQ( counts[ i ].not_run_exactly_once(), 0u ) << "inner spread " << i << ", round " << round;
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// Many items running on the pool spread concurrently, over and over.
TEST( NestedSpread, ConcurrentSpreadsFromFiredWorkRunEveryIterationOnce )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs a worker thread";

    auto const tasks     { static_cast<std::uint32_t>( work_shop.number_of_workers() ) * 2 };
    auto const iterations{ std::uint32_t{ 257 } };

    for ( auto round{ 0 }; round < 100; ++round )
    {
        std::vector<iteration_counts> counts;
        counts.reserve( tasks );
        for ( std::uint32_t i{ 0 }; i < tasks; ++i )
            counts.emplace_back( iterations );

        std::atomic<std::uint32_t> done{ 0 };
        for ( std::uint32_t task{ 0 }; task < tasks; ++task )
        {
            work_shop.fire_and_forget( [&, task]() noexcept
            {
                work_shop.spread_the_sweat( iterations, [&, task]( std::uint32_t const start, std::uint32_t const end ) noexcept
                {
                    counts[ task ].ran( start, end );
                } );
                done.fetch_add( 1, std::memory_order_release );
            } );
        }
        ASSERT_TRUE( wait_for( [&] { return done.load( std::memory_order_acquire ) == tasks; } ) ) << "round " << round;
        for ( std::uint32_t i{ 0 }; i < tasks; ++i )
            ASSERT_EQ( counts[ i ].not_run_exactly_once(), 0u ) << "task " << i << ", round " << round;
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// With every other thread of the pool held, a spread started from a worker is
// run by that worker alone and returns while the others are still held.
TEST( NestedSpread, AWorkerSpreadsAloneWhenThePoolIsBusy )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs a worker thread";

    auto const       iterations{ std::uint32_t{ 4096 } };
    iteration_counts counts{ iterations };
    thread_set       threads;
    std::thread::id  spreading_worker;
    ASSERT_TRUE( settles( work_shop ) );
    ASSERT_TRUE
    (
        with_every_worker_taken
        (
            work_shop,
            [&]() noexcept
            {
                spreading_worker = std::this_thread::get_id();
                work_shop.spread_the_sweat( iterations, [&]( std::uint32_t const start, std::uint32_t const end ) noexcept
                {
                    threads.add_current();
                    counts.ran( start, end );
                } );
            },
            [] {}
        )
    );
    EXPECT_TRUE( threads.only( spreading_worker ) );
    EXPECT_EQ  ( counts.not_run_exactly_once(), 0u );
    EXPECT_TRUE( settles( work_shop ) );
}

// One worker is free and all the others are held, whichever they are: a spread
// started from one of the held workers is joined by the free one.
TEST( NestedSpread, AFreeWorkerJoinsWhileTheOthersAreHeld )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 3 )
        GTEST_SKIP() << "needs at least three worker threads";

    for ( auto round{ 0 }; round < 10; ++round )
    {
        auto const       iterations{ std::uint32_t{ 4096 } };
        iteration_counts counts{ iterations };
        thread_set       threads;
        ASSERT_TRUE
        (
            with_workers_taken
            (
                work_shop,
                1,
                [&]() noexcept
                {
                    work_shop.spread_the_sweat( iterations, [&]( std::uint32_t const start, std::uint32_t const end ) noexcept
                    {
                        threads.add_current();
                        wait_for( [&] { return threads.size() > 1; }, std::chrono::seconds{ 2 } );
                        counts.ran( start, end );
                    } );
                },
                [] {}
            )
        ) << "round " << round;
        EXPECT_EQ( threads.size(), 2u ) << "round " << round;
        EXPECT_EQ( counts.not_run_exactly_once(), 0u );
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// A spread inside a spread inside a spread...: every level starts from a worker
// (or, the outermost one, from the outside), and every leaf runs exactly once.
TEST( NestedSpread, SpreadsNestedSeveralLevelsDeepRunEveryLeafOnce )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs at least one worker thread";

    constexpr std::uint32_t fan_out{ 4 };
    constexpr unsigned      levels { 4 };
    constexpr auto          leaves { fan_out * fan_out * fan_out * fan_out };
    struct nest
    {
        shop &             work_shop;
        iteration_counts & counts;

        void operator()( unsigned const level, std::uint32_t const prefix ) const noexcept
        {
            work_shop.spread_the_sweat( fan_out, [ &, level, prefix ]( std::uint32_t const start, std::uint32_t const end ) noexcept
            {
                for ( auto i{ start }; i < end; ++i )
                {
                    auto const index{ prefix * fan_out + i };
                    if ( level == 1 )
                        counts.ran( index, index + 1 );
                    else
                        ( *this )( level - 1, index );
                }
            } );
        }
    };

    for ( auto round{ 0 }; round < 20; ++round )
    {
        iteration_counts counts{ leaves };
        nest const       spread{ work_shop, counts };
        if ( round % 2 )
            ASSERT_TRUE( run_on_a_worker( work_shop, [ & ]() noexcept { spread( levels, 0 ); } ) ) << "round " << round;
        else
            spread( levels, 0 );
        EXPECT_EQ( counts.not_run_exactly_once(), 0u ) << "round " << round;
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// Workers that wait for the chunks of their nested spreads, which other workers
// are running, are busy: work fired meanwhile has to find the one that is not.
TEST( NestedSpread, FiredProbesRunWhileWorkersWaitForNestedSpreads )
{
    std::atomic<bool    > release    { false };
    std::atomic<unsigned> held       { 0     }; // chunks held on a worker other than the spreading one
    std::atomic<unsigned> probed     { 0     };
    shop                  work_shop;
    test::releases_on_exit const guard{ release };

    auto const workers{ worker_threads( work_shop ) };
    if ( workers < 3 )
        GTEST_SKIP() << "needs at least three worker threads";

    // Each spreader holds two workers: itself, waiting for the chunk that
    // another worker holds.
    auto const spreaders{ ( workers - 1 ) / 2 };
    for ( auto spreader{ 0u }; spreader < spreaders; ++spreader )
    {
        work_shop.fire_and_forget( [ & ]() noexcept
        {
            auto const        spreading_thread{ std::this_thread::get_id() };
            std::atomic<bool> joined{ false };
            work_shop.spread_the_sweat( 2, [ & ]( std::uint32_t, std::uint32_t ) noexcept
            {
                if ( std::this_thread::get_id() != spreading_thread )
                {
                    joined.store( true, std::memory_order_release );
                    held.fetch_add( 1, std::memory_order_release );
                    release.wait( false, std::memory_order_acquire );
                }
                else
                {
                    // Takes one chunk and leaves the other to another worker (if none turns up it runs it too).
                    wait_for( [ & ] { return joined.load( std::memory_order_acquire ); }, std::chrono::seconds{ 2 } );
                }
            } );
        } );
    }
    ASSERT_TRUE( wait_for( [ & ] { return held.load( std::memory_order_acquire ) == spreaders; } ) ) << "not every spread was joined by a worker";

    for ( auto probe{ 0u }; probe < 3; ++probe )
        work_shop.fire_and_forget( [ & ]() noexcept { probed.fetch_add( 1, std::memory_order_release ); } );
    EXPECT_TRUE( wait_for( [ & ] { return probed.load( std::memory_order_acquire ) == 3; }, std::chrono::seconds{ 5 } ) )
        << 3 - probed.load() << " fired probes stayed queued while a worker was free";
}

// Spreads from a thread outside the pool run while work on the pool keeps
// spreading: whoever ends up running whose chunks, every spread runs each of
// its iterations exactly once.
TEST( NestedSpread, SpreadsFromOutsideAndFromWorkersMix )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs a worker thread";

    auto const iterations     { std::uint32_t{ 512 } };
    auto const spreaders      { std::min( worker_threads( work_shop ), 2u ) };
    auto const outside_spreads{ 2000 };
    // A spreader also stops by itself, so that the test ends even if this
    // thread fails before it tells the spreaders to stop.
    auto const nested_limit   { 20000 };

    std::atomic<bool>          stop          { false };
    std::atomic<unsigned>      spreading     { spreaders };
    std::atomic<std::uint64_t> nested_spreads{ 0 };
    std::atomic<std::uint64_t> wrong         { 0 };
    for ( auto spreader{ 0u }; spreader < spreaders; ++spreader )
    {
        work_shop.fire_and_forget( [&]() noexcept
        {
            for ( auto spread{ 0 }; ( spread < nested_limit ) && !stop.load( std::memory_order_acquire ); ++spread )
            {
                iteration_counts counts{ iterations };
                work_shop.spread_the_sweat( iterations, [&]( std::uint32_t const start, std::uint32_t const end ) noexcept { counts.ran( start, end ); } );
                wrong         .fetch_add( counts.not_run_exactly_once(), std::memory_order_relaxed );
                nested_spreads.fetch_add( 1                            , std::memory_order_relaxed );
            }
            spreading.fetch_sub( 1, std::memory_order_release );
        } );
    }

    for ( auto spread{ 0 }; spread < outside_spreads; ++spread )
    {
        iteration_counts counts{ iterations };
        work_shop.spread_the_sweat( iterations, [&]( std::uint32_t const start, std::uint32_t const end ) noexcept { counts.ran( start, end ); } );
        if ( counts.not_run_exactly_once() != 0 )
        {
            ADD_FAILURE() << "outside spread " << spread;
            break;
        }
    }
    EXPECT_TRUE( wait_for( [&] { return nested_spreads.load( std::memory_order_relaxed ) > 0; } ) );
    stop.store( true, std::memory_order_release );
    ASSERT_TRUE( wait_for( [&] { return spreading.load( std::memory_order_acquire ) == 0; } ) );
    EXPECT_EQ  ( wrong.load(), 0u );
    EXPECT_TRUE( settles( work_shop ) );
}

// A worker that keeps spreading while the rest of the pool stays busy does not
// pile work up for the others: once they are let go the shop empties.
TEST( NestedSpread, SpreadingOverAndOverOnABusyPoolLeavesNothingBehind )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs a worker thread";

    auto const                 spreads   { std::uint32_t{ 100'000 } };
    auto const                 iterations{ std::uint32_t{ 64      } };
    std::atomic<std::uint64_t> ran{ 0 };
    ASSERT_TRUE( settles( work_shop ) );
    ASSERT_TRUE
    (
        with_every_worker_taken
        (
            work_shop,
            [&]() noexcept
            {
                for ( std::uint32_t spread{ 0 }; spread < spreads; ++spread )
                {
                    work_shop.spread_the_sweat( iterations, [&]( std::uint32_t const start, std::uint32_t const end ) noexcept
                    {
                        ran.fetch_add( end - start, std::memory_order_relaxed );
                    } );
                }
            },
            [] {}
        )
    );
    EXPECT_EQ  ( ran.load(), std::uint64_t{ spreads } * iterations );
    EXPECT_TRUE( settles( work_shop ) );

    // The pool is as good as new: a plain spread uses the workers again.
    if ( worker_threads( work_shop ) >= 2 )
    {
        thread_set threads;
        work_shop.spread_the_sweat( static_cast<std::uint32_t>( work_shop.number_of_workers() ) * 64, [&]( std::uint32_t, std::uint32_t ) noexcept
        {
            threads.add_current();
            wait_for( [&] { return threads.size() > 1; }, std::chrono::seconds{ 2 } );
        } );
        EXPECT_GT( threads.size(), 1u );
    }
}

// Spreads made while every worker is taken leave their queue entries behind
// until long after the spreads have returned, and the workers get to them while
// the same caller, from the same stack frame, is in the middle of later spreads.
// The state of a spread is on its caller's stack (see stack_spread in
// generic.cpp), at the same address every time round the loop here, and the
// stack is overwritten after every return: no chunk may run after its spread
// returned, and no spread may return while one of its chunks still runs.
TEST( NestedSpread, NoWorkerTouchesTheStateOfASpreadThatReturned )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs a worker thread";

    constexpr std::uint32_t spreads   { 20'000 };
    constexpr std::uint32_t iterations{ 64     };
    struct record
    {
        std::atomic<std::uint32_t> ran     { 0     };
        std::atomic<bool         > returned{ false };
    };
    auto const                 records{ std::make_unique<record[]>( spreads ) };
    std::atomic<std::uint32_t> made           { 0 };
    std::atomic<std::uint32_t> after_return   { 0 };
    std::atomic<std::uint32_t> wrong_when_done{ 0 };
    std::thread                caller;
    ASSERT_TRUE( settles( work_shop ) );
    auto const pool_was_taken
    {
        with_every_worker_taken
        (
            work_shop,
            []() noexcept {},
            [&]
            {
                caller = std::thread
                {
                    [&]
                    {
                        for ( std::uint32_t spread{ 0 }; spread < spreads; ++spread )
                        {
                            auto & mine{ records[ spread ] };
                            spread_once( work_shop, iterations, mine.ran, mine.returned, after_return );
                            scribble_over_the_stack();
                            if ( mine.ran.load( std::memory_order_relaxed ) != iterations )
                                wrong_when_done.fetch_add( 1, std::memory_order_relaxed );
                            mine.returned.store( true, std::memory_order_release );
                            made.store( spread + 1, std::memory_order_release );
                        }
                    }
                };
                // Let the workers go while the caller is still at it.
                wait_for( [&] { return made.load( std::memory_order_acquire ) >= spreads / 4; } );
            }
        )
    };
    if ( caller.joinable() )
        caller.join();
    ASSERT_TRUE( pool_was_taken );
    EXPECT_EQ  ( after_return   .load(), 0u ) << "chunks ran after their spread had returned";
    EXPECT_EQ  ( wrong_when_done.load(), 0u ) << "spreads returned before all their chunks had run";
    std::uint32_t wrong_in_the_end{ 0 };
    for ( std::uint32_t spread{ 0 }; spread < spreads; ++spread )
        wrong_in_the_end += ( records[ spread ].ran.load( std::memory_order_relaxed ) != iterations );
    EXPECT_EQ  ( wrong_in_the_end, 0u );
    EXPECT_TRUE( settles( work_shop ) );
}

namespace
{
    // A spread of fan_out iterations, each of which is a spread one level
    // further down, levels deep; a leaf yields to keep the spreads above it
    // open a little longer.
    struct binary_nest
    {
        shop             & work_shop;
        iteration_counts & counts;
        unsigned           fan_out{ 2 };

        void operator()( unsigned const level, std::uint32_t const prefix ) const noexcept
        {
            work_shop.spread_the_sweat( fan_out, [ &, level, prefix ]( std::uint32_t const start, std::uint32_t const end ) noexcept
            {
                for ( auto i{ start }; i < end; ++i )
                {
                    auto const index{ prefix * fan_out + i };
                    if ( level == 1 )
                    {
                        counts.ran( index, index + 1 );
                        std::this_thread::yield();
                    }
                    else
                        ( *this )( level - 1, index );
                }
            } );
        }
    }; // struct binary_nest
} // anonymous namespace

// Spreads nested deeper than the shop keeps slots for one thread (see
// spread_slot in generic.cpp): the deeper ones run on their callers, and every
// leaf still runs exactly once, whether the outermost one starts outside the
// pool or on one of its workers.
TEST( NestedSpread, SpreadsDeeperThanAThreadsSlotsRunEveryLeafOnce )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs a worker thread";

    constexpr unsigned levels{ 10 };
    constexpr auto     leaves{ std::uint32_t{ 1 } << levels };
    for ( auto round{ 0 }; round < 10; ++round )
    {
        iteration_counts  counts{ leaves };
        binary_nest const spread{ work_shop, counts };
        if ( round % 2 )
            ASSERT_TRUE( run_on_a_worker( work_shop, [ & ]() noexcept { spread( levels, 0 ); } ) ) << "round " << round;
        else
            spread( levels, 0 );
        EXPECT_EQ( counts.not_run_exactly_once(), 0u ) << "round " << round;
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// More threads outside the pool spread at once, each a spread inside a spread,
// than the shop has slots for them (64): those that find none run on their
// callers, and every leaf runs exactly once.
TEST( NestedSpread, MoreOutsideThreadsThanSharedSlotsSpreadToo )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs a worker thread";

    constexpr unsigned      outsiders { 64 + 8 };
    constexpr std::uint32_t fan_out   { 2 };
    constexpr std::uint32_t leaves    { fan_out * fan_out };
#if SWEATER_TEST_OVERRIDES_EVENTS
    auto const without_slot_before{ test_events::spreads_without_slot.load() };
#endif
    for ( auto round{ 0 }; round < 5; ++round )
    {
        std::vector<std::unique_ptr<iteration_counts>> counts;
        for ( unsigned outsider{ 0 }; outsider < outsiders; ++outsider )
            counts.push_back( std::make_unique<iteration_counts>( leaves ) );
        // A leaf waits (for a bounded time) until every outsider has reached
        // one, so that the outsiders' spreads are all open at once.
        std::atomic<unsigned>    at_a_leaf{ 0 };
        std::vector<std::thread> threads;
        for ( unsigned outsider{ 0 }; outsider < outsiders; ++outsider )
        {
            threads.emplace_back( [ &, outsider ]
            {
                auto &            mine{ *counts[ outsider ] };
                std::atomic<bool> first{ true };
                work_shop.spread_the_sweat( fan_out, [ & ]( std::uint32_t const outer_start, std::uint32_t const outer_end ) noexcept
                {
                    for ( auto outer{ outer_start }; outer < outer_end; ++outer )
                    {
                        work_shop.spread_the_sweat( fan_out, [ &, outer ]( std::uint32_t const start, std::uint32_t const end ) noexcept
                        {
                            if ( first.exchange( false, std::memory_order_relaxed ) ) // once per outsider, on whichever thread runs its first leaf
                                at_a_leaf.fetch_add( 1, std::memory_order_release );
                            wait_for( [ & ] { return at_a_leaf.load( std::memory_order_acquire ) >= outsiders; }, std::chrono::seconds{ 2 } );
                            mine.ran( outer * fan_out + start, outer * fan_out + end );
                        } );
                    }
                } );
            } );
        }
        for ( auto & thread : threads )
            thread.join();
        for ( unsigned outsider{ 0 }; outsider < outsiders; ++outsider )
            EXPECT_EQ( counts[ outsider ]->not_run_exactly_once(), 0u ) << "round " << round << ", outsider " << outsider;
    }
#if SWEATER_TEST_OVERRIDES_EVENTS
    EXPECT_GT( test_events::spreads_without_slot.load(), without_slot_before ) << "every spread found a slot: the test did not test what it says";
#endif
    EXPECT_TRUE( settles( work_shop ) );
}

#if PSI_SWEATER_EXACT_WORKER_SELECTION && PSI_SWEATER_SPIN_BEFORE_SUSPENSION && SWEATER_TEST_OVERRIDES_EVENTS
// Workers that spin for work join a spread that they see open, without an entry
// in a queue. An awaited spread tells them, as a blocking one does.
TEST( NestedSpread, SpinningWorkersJoinWithoutAnInvite )
{
    workers_always_spin const spin;
    for ( auto const awaited : { false, true } )
    {
        // Of its own: a worker that has not seen the first spread announced yet
        // would look at its slot again, and find the second spread there.
        shop work_shop;
        if ( worker_threads( work_shop ) < 3 )
            GTEST_SKIP() << "needs three worker threads: the invite and the ticket can each hold one";
        holds_item_takers holds;
        thread_set        threads;
        std::atomic<bool> ended{ false };
        auto const        chunk{ [ & ]( std::uint32_t, std::uint32_t ) noexcept
        {
            threads.add_current();
            wait_for( [ & ] { return threads.size() > 1; }, std::chrono::seconds{ 5 } );
        } };
        auto const await_spread{ [ & ]() -> test::detached { co_await work_shop.spread_async( 2, chunk ); ended = true; } }; // outlives the coroutine
        test_events::stops = &holds;
        if ( awaited )
            await_spread();
        else
        {
            work_shop.spread_the_sweat( 2, chunk );
            ended = true;
        }
        EXPECT_TRUE( wait_for( [ & ] { return ended.load(); } ) );
        EXPECT_EQ( threads.size(), 2U ) << ( awaited ? "awaited" : "blocking" );
        holds.release = true;
        EXPECT_TRUE( settles( work_shop ) ); // nobody uses holds any more
        test_events::stops = nullptr;
    }
}
#endif // the workers spin

#if SWEATER_TEST_OVERRIDES_EVENTS
namespace
{
    // Opens awaited spreads on one thread, each in a chunk of the one before,
    // and holds the worker that joins until the last spread, which can be a
    // blocking one, has started.
    struct open_awaited_spreads
    {
        shop &                work_shop;
        unsigned const        awaited;
        bool const            then_a_blocking_one;
        std::thread::id const opener  { std::this_thread::get_id() };
        std::atomic<bool>     all_open{ false };
        std::atomic<unsigned> ended   { 0     };

        test::detached open( unsigned const spreads_open )
        {
            auto first{ true }; // only the opener uses it
            co_await work_shop.spread_async( 2, [ &, spreads_open ]( std::uint32_t, std::uint32_t ) noexcept
            {
                if ( ( std::this_thread::get_id() == opener ) && std::exchange( first, false ) )
                {
                    if ( spreads_open + 1 < awaited )
                        open( spreads_open + 1 );
                    else
                    {
                        if ( then_a_blocking_one )
                            work_shop.spread_the_sweat( 2, []( std::uint32_t, std::uint32_t ) noexcept {} );
                        all_open = true;
                    }
                }
                wait_for( [ & ] { return all_open.load(); } );
            } );
            ++ended;
        }
    }; // struct open_awaited_spreads
} // anonymous namespace

// Awaited spreads, and the blocking ones of threads outside the pool, take a
// shared slot. All 64 of them can be used, also by one thread.
TEST( NestedSpread, OneThreadFindsEverySharedSlot )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs a worker thread";
    // One worker, which one chunk holds: the opener gets a chunk of every spread.
    work_shop.set_max_allowed_threads( 1 + PSI_SWEATER_USE_CALLER_THREAD );

    for ( auto const last_one_blocks : { false, true } )
    {
        for ( auto const count : { 64U, 65U } )
        {
            auto const without_slot_before{ test_events::spreads_without_slot.load() };
            auto const awaited{ count - last_one_blocks };
            open_awaited_spreads spreads{ work_shop, awaited, last_one_blocks };
            spreads.open( 0 );
            ASSERT_TRUE( wait_for( [ & ] { return spreads.ended.load() == awaited; } ) );
            EXPECT_EQ( test_events::spreads_without_slot.load() - without_slot_before, count - 64U ) << count << " spreads" << ( last_one_blocks ? ", the last one blocking" : "" );
            ASSERT_TRUE( settles( work_shop ) );
        }
    }
}
#endif // SWEATER_TEST_OVERRIDES_EVENTS

// Threads that keep spreading while every worker is held leave at most one
// queue entry each behind (the ticket of the slot they spread in, see
// spread_slot in generic.cpp), however many spreads they make, and the shop
// empties once the workers are let go.
TEST( NestedSpread, SpreadingThreadsLeaveAtMostOneTicketEachOnABusyPool )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs a worker thread";

    constexpr unsigned      spreaders{ 4    };
    constexpr std::uint32_t spreads  { 2000 };
    auto const              workers  { worker_threads( work_shop ) };
    std::uint32_t           peak_above_baseline{ 0 };
    std::uint32_t           left_above_baseline{ 0 };
    std::atomic<std::uint64_t> ran{ 0 };
    ASSERT_TRUE
    (
        with_every_worker_taken
        (
            work_shop,
            []() noexcept {},
            [&]
            {
                auto const baseline{ static_cast<std::uint32_t>( work_shop.number_of_items() ) };
                std::atomic<unsigned>    running{ spreaders };
                std::vector<std::thread> threads;
                for ( unsigned spreader{ 0 }; spreader < spreaders; ++spreader )
                {
                    threads.emplace_back( [ & ]
                    {
                        for ( std::uint32_t spread{ 0 }; spread < spreads; ++spread )
                            work_shop.spread_the_sweat( 64, [ & ]( std::uint32_t const start, std::uint32_t const end ) noexcept { ran.fetch_add( end - start, std::memory_order_relaxed ); } );
                        running.fetch_sub( 1, std::memory_order_release );
                    } );
                }
                while ( running.load( std::memory_order_acquire ) )
                {
                    auto const items{ static_cast<std::uint32_t>( work_shop.number_of_items() ) };
                    peak_above_baseline = std::max( peak_above_baseline, items - std::min( items, baseline ) );
                    std::this_thread::yield();
                }
                for ( auto & thread : threads )
                    thread.join();
                auto const items{ static_cast<std::uint32_t>( work_shop.number_of_items() ) };
                left_above_baseline = items - std::min( items, baseline );
            }
        )
    );
    EXPECT_EQ  ( ran.load(), std::uint64_t{ spreaders } * spreads * 64 );
    // While it runs its own chunks each spreading thread counts as an item of
    // the shop, beside the ticket it may have queued, and a worker can hold at
    // most one invite.
    EXPECT_LE  ( peak_above_baseline, 2 * spreaders + workers ) << "entries piled up while the workers were held";
    EXPECT_LE  ( left_above_baseline, spreaders           ) << "more than a ticket per thread was left behind";
    EXPECT_TRUE( settles( work_shop ) );
}

// A spread that starts right after another one on an idle pool, while what
// the first one queued may still be waiting for a worker, gets as many workers
// as a spread on a fresh pool: what an earlier spread left behind does not
// limit a later one.
TEST( NestedSpread, ALongSpreadRightAfterAShortOneGetsItsWorkers )
{
    shop work_shop;
    auto const workers{ worker_threads( work_shop ) };
    if ( workers < 2 )
        GTEST_SKIP() << "needs at least two worker threads";

    auto const    wanted    { workers / 2 };
    auto const    iterations{ static_cast<std::uint32_t>( work_shop.number_of_workers() ) * 16 };
    std::uint32_t short_of_workers{ 0 };
    for ( auto round{ 0 }; round < 200; ++round )
    {
        work_shop.spread_the_sweat( workers, []( std::uint32_t, std::uint32_t ) noexcept {} );
        thread_set threads;
        work_shop.spread_the_sweat( iterations, [ & ]( std::uint32_t, std::uint32_t ) noexcept
        {
            threads.add_current();
            wait_for( [ & ] { return threads.size() >= wanted; }, std::chrono::seconds{ 5 } );
        } );
        short_of_workers += ( threads.size() < wanted );
    }
    EXPECT_EQ  ( short_of_workers, 0u ) << "rounds in which fewer than " << wanted << " threads took part";
    EXPECT_TRUE( settles( work_shop ) );
}

// Workers that are busy when a spread starts join it as they become free,
// although every thread that already took part is stuck inside a chunk (the
// chunks wait for more threads to take part) and so cannot pass anything on:
// a worker that runs out of work finds the spread by its ticket, and puts the
// ticket back for the next one. Before that the same caller spreads once on
// an idle pool, which leaves its ticket for a worker to discard: the ticket
// of the next spread in that slot must still be found.
TEST( NestedSpread, WorkersThatBecomeFreeJoinASpreadThatIsRunning )
{
    shop work_shop;
    auto const workers{ worker_threads( work_shop ) };
    if ( workers < 2 )
        GTEST_SKIP() << "needs at least two worker threads";

    auto const everyone{ spreading_threads( work_shop ) };
    auto const wanted  { std::max( 2u, workers / 2 ) };
    for ( auto attempt{ 0 }; ; ++attempt )
    {
        ASSERT_LT( attempt, 100 ) << "the pool could not be taken";
        work_shop.spread_the_sweat( everyone, []( std::uint32_t, std::uint32_t ) noexcept {} );
        ASSERT_TRUE( settles( work_shop ) );

        // Every thread of the pool held by a chunk of its own, each until it
        // is let go, one at a time in the order they arrived.
        std::atomic<std::uint32_t> arrived     { 0     };
        std::atomic<std::uint32_t> let_go      { 0     };
        std::atomic<bool         > shared      { false };
        std::atomic<bool         > give_up     { false };
        auto const                 holders     { std::make_unique<std::atomic<std::thread::id>[]>( everyone ) };
        std::thread::id            hold_caller;
        std::thread holder
        {
            [ & ]
            {
                hold_caller = std::this_thread::get_id();
                work_shop.spread_the_sweat( everyone, [ & ]( std::uint32_t const start, std::uint32_t const end ) noexcept
                {
                    if ( ( end - start ) != 1 )
                        shared.store( true, std::memory_order_release );
                    auto const mine{ arrived.fetch_add( 1, std::memory_order_acq_rel ) };
                    if ( mine < everyone )
                        holders[ mine ].store( std::this_thread::get_id(), std::memory_order_release );
                    wait_for( [ & ] { return ( let_go.load( std::memory_order_acquire ) > mine ) || give_up.load( std::memory_order_acquire ); } );
                } );
            }
        };
        auto const taken
        {
            wait_for( [ & ] { return arrived.load( std::memory_order_acquire ) == everyone; }, std::chrono::milliseconds{ 500 } ) &&
            !shared.load( std::memory_order_acquire )
        };
        if ( !taken )
        {
            give_up.store( true, std::memory_order_release );
            holder.join();
            continue;
        }
        auto const hold_caller_id{ hold_caller }; // written before the holder's own chunk arrived

        thread_set  threads;
        std::thread releaser
        {
            [ & ]
            {
                for ( std::uint32_t next{ 0 }; ( next < everyone ) && ( threads.size() < wanted ); ++next )
                {
                    auto const before{ threads.size() };
                    let_go.store( next + 1, std::memory_order_release );
                    if ( holders[ next ].load( std::memory_order_acquire ) != hold_caller_id ) // the holding spread's caller is not a worker
                        wait_for( [ & ] { return threads.size() > before; }, std::chrono::seconds{ 5 } );
                }
                let_go.store( everyone, std::memory_order_release );
            }
        };
        work_shop.spread_the_sweat( everyone * 16, [ & ]( std::uint32_t, std::uint32_t ) noexcept
        {
            threads.add_current();
            wait_for( [ & ] { return threads.size() >= wanted; }, std::chrono::seconds{ 10 } );
        } );
        releaser.join();
        holder  .join();
        EXPECT_GE( threads.size(), wanted ) << "workers that became free did not join the spread";
        break;
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// The workers of a spread arrive while its caller is still in its first
// chunk: the caller wakes one worker and every worker that joins wakes more, so
// how many threads take part does not depend on the caller ever getting past a
// chunk.
TEST( NestedSpread, WorkersArriveWhileTheCallerIsInItsFirstChunk )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 7 )
        GTEST_SKIP() << "needs at least seven worker threads";

    constexpr unsigned wanted    { 8 };
    auto const         iterations{ static_cast<std::uint32_t>( work_shop.number_of_workers() ) * 16 };
    for ( auto round{ 0 }; round < 20; ++round )
    {
        ASSERT_TRUE( settles( work_shop ) );
        thread_set threads;
        work_shop.spread_the_sweat( iterations, [ & ]( std::uint32_t, std::uint32_t ) noexcept
        {
            threads.add_current();
            wait_for( [ & ] { return threads.size() >= wanted; }, std::chrono::seconds{ 5 } );
        } );
        EXPECT_GE( threads.size(), wanted ) << "round " << round;
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// A spread's chunks shrink as it drains: the first ones are half a
// participant's share, the last ones a sixteenth of it, so that the
// participants run out of chunks close together. The chunks cover every
// iteration exactly once, whatever the number of iterations.
TEST( NestedSpread, TheLastChunksOfASpreadAreSmallerThanItsFirst )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs a worker thread";

    auto const participants{ worker_threads( work_shop ) + 1 }; // an outside caller and every worker
    for ( std::uint32_t const iterations : { 1U, 2U, participants - 1, participants, participants + 1, 3 * participants, 16 * participants - 1, 16 * participants, 64 * participants + 7, 100'000U } )
    {
        if ( !iterations )
            continue;
        // The workers of the spread before must be idle again, or the caller
        // finds nobody to invite and runs this one alone in larger claims.
        ASSERT_TRUE( settles( work_shop ) );
        std::this_thread::sleep_for( std::chrono::milliseconds{ 20 } );
        std::mutex                                         chunks_mutex;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> chunks;
        std::set<std::thread::id>                          threads;
        std::unique_ptr<std::atomic<std::uint32_t>[]>      ran{ new std::atomic<std::uint32_t>[ iterations ]{} };
        work_shop.spread_the_sweat( iterations, [ & ]( std::uint32_t const start, std::uint32_t const end ) noexcept
        {
            {
                std::scoped_lock const lock{ chunks_mutex };
                chunks.emplace_back( start, end );
                threads.insert( std::this_thread::get_id() );
            }
            for ( auto i{ start }; i < end; ++i )
                ran[ i ].fetch_add( 1, std::memory_order_relaxed );
        } );
        std::uint32_t wrong{ 0 };
        for ( std::uint32_t i{ 0 }; i < iterations; ++i )
            wrong += ( ran[ i ].load( std::memory_order_relaxed ) != 1 );
        EXPECT_EQ( wrong, 0U ) << iterations << " iterations";

        std::ranges::sort( chunks );
        ASSERT_FALSE( chunks.empty() );
        EXPECT_EQ( chunks.front().first, 0U );
        EXPECT_EQ( chunks.back ().second, iterations );
        for ( std::size_t i{ 1 }; i < chunks.size(); ++i )
            EXPECT_EQ( chunks[ i - 1 ].second, chunks[ i ].first ) << iterations << " iterations, chunk " << i;

        // A spread that ran on its caller alone (no shared slot free, or no
        // worker in time) is one chunk; otherwise the first chunk is half a
        // share and the last one about a sixteenth.
        if ( ( iterations >= 16 * participants ) && ( chunks.size() > 1 ) && ( threads.size() > 1 ) )
        {
            auto const first{ chunks.front().second - chunks.front().first };
            auto const last { chunks.back ().second - chunks.back ().first };
            EXPECT_GE( first, iterations / 2 / participants     ) << iterations << " iterations";
            EXPECT_LE( first, iterations / 2 / participants + 1 ) << iterations << " iterations";
            EXPECT_LE( last, iterations / ( 16 * participants ) + 1 ) << iterations << " iterations";
            EXPECT_GT( first, 4 * last ) << iterations << " iterations";
        }
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// A thread that spreads over the same range again and again finds the
// participants on the same chunks of it: each chunk of the rounds that halve
// the range has an owner, who takes it first. Chunks claimed in the order the
// participants come would put a different thread on most of them every time,
// and the data a thread worked on before would be in another core's cache.
// The test looks at the chunks of the first round. It uses at most 8 threads:
// a worker that is kept off its core loses its chunks to the others, as it
// should, and on a machine whose cores are busy with other work a pool of
// every hardware thread would measure that load.
TEST( NestedSpread, ARepeatedSpreadRunsItsFirstChunksOnTheSameThreads )
{
    shop work_shop;
    work_shop.set_max_allowed_threads( std::min<hardware_concurrency_t>( work_shop.number_of_workers(), 8 ) );
    if ( worker_threads( work_shop ) < 3 )
        GTEST_SKIP() << "needs at least three worker threads";

    auto const participants{ worker_threads( work_shop ) + 1 };
    auto const iterations  { participants * 64 };
    auto const share       { iterations / 2 / participants }; // the size of a chunk of the first round
    std::unique_ptr<std::atomic<std::thread::id>[]> ran_by  { new std::atomic<std::thread::id>[ participants ]{} };
    std::vector<std::thread::id>                    previous( participants );
    // Chunks that stay on their threads by chance: one in `participants`. A pool that
    // hands the chunks out in the order the threads arrive stays at that, whatever
    // the load. A thread that was kept off its core loses its chunks to the
    // others, so a busy machine lowers the share too: the test passes if one of
    // a few runs stays clearly above chance (one and a half times it).
    double best_share{ 0 };
    for ( auto attempt{ 0 }; ( attempt < 3 ) && ( best_share * participants < 1.5 ); ++attempt )
    {
        unsigned same{ 0 }, compared{ 0 };
        for ( auto round{ 0 }; round < 40; ++round )
        {
            work_shop.spread_the_sweat( iterations, [ & ]( std::uint32_t const start, std::uint32_t const end ) noexcept
            {
                if ( ( start < share * participants ) && ( start % share == 0 ) )
                    ran_by[ start / share ].store( std::this_thread::get_id(), std::memory_order_relaxed );
                auto const until{ steady::now() + std::chrono::microseconds{ 20 } * ( end - start ) };
                while ( steady::now() < until ) {}
            } );
            for ( unsigned chunk{ 0 }; chunk < participants; ++chunk )
            {
                auto const by{ ran_by[ chunk ].load( std::memory_order_relaxed ) };
                if ( round > 0 ) { same += ( by == previous[ chunk ] ); ++compared; }
                previous[ chunk ] = by;
            }
        }
        best_share = std::max( best_share, static_cast<double>( same ) / compared );
    }
    if ( !test::thread_sanitizer ) // which keeps the workers off their cores for too long: races only
    {
        EXPECT_GE( best_share * participants, 1.5 ) << "at best " << best_share << " of the chunks of the first round ran on the thread that ran them the time before, with " << participants << " threads";
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// Spreads nested in an outer spread that has every thread of the pool inside
// one of its chunks cannot get another worker, and they leave nothing to pile
// up: one ticket per thread, reused by each of its next spreads.
TEST( NestedSpread, NestedSpreadsOnASaturatedPoolLeaveOneTicketPerThread )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs a worker thread";

    auto const              everyone     { spreading_threads( work_shop ) };
    constexpr std::uint32_t inner_spreads{ 1000 };
    for ( auto attempt{ 0 }; ; ++attempt )
    {
        ASSERT_LT( attempt, 100 ) << "the pool could not be taken";
        ASSERT_TRUE( settles( work_shop ) );
        std::atomic<std::uint32_t> arrived   { 0     };
        std::atomic<std::uint32_t> finished  { 0     };
        std::atomic<bool         > shared    { false };
        std::atomic<std::uint32_t> peak_items{ 0     };
        std::atomic<std::uint32_t> baseline  { 0     };
        work_shop.spread_the_sweat( everyone, [ & ]( std::uint32_t const start, std::uint32_t const end ) noexcept
        {
            if ( ( end - start ) != 1 )
                shared.store( true, std::memory_order_release );
            if ( arrived.fetch_add( 1, std::memory_order_acq_rel ) + 1 == everyone )
                baseline.store( static_cast<std::uint32_t>( work_shop.number_of_items() ), std::memory_order_release );
            if ( !wait_for( [ & ] { return arrived.load( std::memory_order_acquire ) >= everyone; }, std::chrono::milliseconds{ 500 } ) || shared.load( std::memory_order_acquire ) )
            {
                shared.store( true, std::memory_order_release );
                return;
            }
            for ( std::uint32_t inner{ 0 }; inner < inner_spreads; ++inner )
            {
                work_shop.spread_the_sweat( everyone, []( std::uint32_t, std::uint32_t ) noexcept {} );
                auto const items{ static_cast<std::uint32_t>( work_shop.number_of_items() ) };
                for ( auto peak{ peak_items.load( std::memory_order_relaxed ) }; ( items > peak ) && !peak_items.compare_exchange_weak( peak, items, std::memory_order_relaxed ); ) {}
            }
            // Nobody leaves before everyone is done: one that did would go
            // looking for work, and join the others' inner spreads.
            finished.fetch_add( 1, std::memory_order_acq_rel );
            wait_for( [ & ] { return ( finished.load( std::memory_order_acquire ) >= everyone ) || shared.load( std::memory_order_acquire ); } );
        } );
        if ( shared.load( std::memory_order_acquire ) )
            continue;
        auto const above{ peak_items.load() - std::min( peak_items.load(), baseline.load() ) };
        EXPECT_LE( above, 2 * everyone ) << "entries piled up: a ticket and a running spread per thread are expected";
        break;
    }
    EXPECT_TRUE( settles( work_shop ) );
}

#if PSI_SWEATER_EXACT_WORKER_SELECTION // otherwise the pool does not know that no worker is idle
// A spread nested in an outer spread that has every thread of the pool inside
// one of its chunks cannot get another worker and is run by its caller alone,
// which then takes several chunks with each claim instead of one: as many
// chunks as a share of the participants, not the five claims of every
// participant.
TEST( NestedSpread, ANestedSpreadRunByItsCallerAloneClaimsFewerChunks )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 2 )
        GTEST_SKIP() << "needs at least two worker threads";

    auto const                 everyone    { spreading_threads( work_shop ) };
    auto const                 iterations  { everyone * 64 };
    constexpr std::uint32_t    inner_spreads{ 50 };
    for ( auto attempt{ 0 }; ; ++attempt )
    {
        ASSERT_LT( attempt, 100 ) << "the pool could not be taken";
        ASSERT_TRUE( settles( work_shop ) );
        std::atomic<std::uint32_t> arrived       { 0     };
        std::atomic<std::uint32_t> finished      { 0     };
        std::atomic<bool         > shared        { false };
        std::atomic<std::uint32_t> alone_spreads { 0     };
        std::atomic<std::uint32_t> alone_chunks  { 0     };
        work_shop.spread_the_sweat( everyone, [ & ]( std::uint32_t const start, std::uint32_t const end ) noexcept
        {
            if ( ( end - start ) != 1 )
                shared.store( true, std::memory_order_release );
            arrived.fetch_add( 1, std::memory_order_acq_rel );
            if ( !wait_for( [ & ] { return arrived.load( std::memory_order_acquire ) >= everyone; }, std::chrono::milliseconds{ 500 } ) || shared.load( std::memory_order_acquire ) )
            {
                shared.store( true, std::memory_order_release );
                return;
            }
            for ( std::uint32_t inner{ 0 }; inner < inner_spreads; ++inner )
            {
                std::atomic<std::uint32_t> chunks      { 0     };
                std::atomic<bool         > other_thread{ false };
                auto const                 caller      { std::this_thread::get_id() };
                work_shop.spread_the_sweat( iterations, [ & ]( std::uint32_t, std::uint32_t ) noexcept
                {
                    if ( std::this_thread::get_id() != caller )
                        other_thread.store( true, std::memory_order_relaxed );
                    chunks.fetch_add( 1, std::memory_order_relaxed );
                } );
                if ( !other_thread.load( std::memory_order_relaxed ) )
                {
                    alone_spreads.fetch_add( 1, std::memory_order_relaxed );
                    alone_chunks .fetch_add( chunks.load( std::memory_order_relaxed ), std::memory_order_relaxed );
                }
            }
            finished.fetch_add( 1, std::memory_order_acq_rel );
            wait_for( [ & ] { return ( finished.load( std::memory_order_acquire ) >= everyone ) || shared.load( std::memory_order_acquire ); } );
        } );
        if ( shared.load( std::memory_order_acquire ) )
            continue;
        if ( alone_spreads.load() )
        {
            EXPECT_LE( alone_chunks.load(), alone_spreads.load() * ( 2 * everyone + 7 ) ) << "the callers claimed chunk by chunk although nobody could join them";
        }
        break;
    }
    EXPECT_TRUE( settles( work_shop ) );
}
#endif // PSI_SWEATER_EXACT_WORKER_SELECTION

// A spread nested in an outer spread that is narrower than the pool (here two
// iterations, one worker besides the caller) gets the idle workers that the
// outer one leaves: the first inner spread starts, as a rule, before the outer
// one has its other worker, its chunks wait until three threads took part in
// it, and the other outer iteration waits for that too, so its caller never
// gets to a second chunk and nobody else runs out of work: only workers that it
// invites at its start can make it.
TEST( NestedSpread, ANestedSpreadInsideANarrowOneGetsTheIdleWorkers )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 6 )
        GTEST_SKIP() << "needs at least six worker threads";

    constexpr unsigned wanted    { 3 };
    auto const         iterations{ static_cast<std::uint32_t>( work_shop.number_of_workers() ) * 16 };
    for ( auto round{ 0 }; round < 20; ++round )
    {
        ASSERT_TRUE( settles( work_shop ) );
        std::atomic<bool> first    { true  };
        std::atomic<bool> timed_out{ false };
        thread_set        first_inner, second_inner;
        auto const inner{ [ & ]( thread_set & threads ) noexcept
        {
            work_shop.spread_the_sweat( iterations, [ & ]( std::uint32_t, std::uint32_t ) noexcept
            {
                threads.add_current();
                if ( !wait_for( [ & ] { return threads.size() >= wanted; }, std::chrono::seconds{ 5 } ) )
                    timed_out.store( true, std::memory_order_relaxed );
            } );
        } };
        work_shop.spread_the_sweat( 2, [ & ]( std::uint32_t const start, std::uint32_t const end ) noexcept
        {
            for ( auto outer{ start }; outer < end; ++outer )
            {
                if ( first.exchange( false, std::memory_order_acq_rel ) )
                {
                    inner( first_inner );
                }
                else
                {
                    wait_for( [ & ] { return first_inner.size() >= wanted; }, std::chrono::seconds{ 5 } );
                    inner( second_inner );
                }
            }
        } );
        EXPECT_GE( first_inner .size(), wanted ) << "round " << round;
        EXPECT_GE( second_inner.size(), wanted ) << "round " << round;
        // A spread that invited nobody at its start gets its workers only after
        // its caller gave up waiting in the first chunk.
        EXPECT_FALSE( timed_out.load() ) << "a chunk waited in vain for three threads, round " << round;
    }
    EXPECT_TRUE( settles( work_shop ) );
}

#if SWEATER_TEST_OVERRIDES_EVENTS
// Spreads made while every worker is busy do not leave the workers a signal
// each to wake up for later: once the pool is free again the workers look for
// work a number of times that does not grow with the number of those spreads.
TEST( NestedSpread, SpreadsOnABusyPoolDoNotLeaveTheWorkersASignalEach )
{
    shop work_shop;
    auto const workers{ worker_threads( work_shop ) };
    if ( workers < 1 )
        GTEST_SKIP() << "needs a worker thread";

    constexpr std::uint32_t spreads{ 20'000 };
    std::uint64_t           waits_before{ 0 };
    ASSERT_TRUE
    (
        with_every_worker_taken
        (
            work_shop,
            []() noexcept {},
            [&]
            {
                for ( std::uint32_t spread{ 0 }; spread < spreads; ++spread )
                    work_shop.spread_the_sweat( 64, []( std::uint32_t, std::uint32_t ) noexcept {} );
                waits_before = test_events::worker_wakes.load();
            }
        )
    );
    EXPECT_TRUE( settles( work_shop ) );
    std::this_thread::sleep_for( std::chrono::milliseconds{ 300 } );
    auto const waits{ test_events::worker_wakes.load() - waits_before };
    EXPECT_LE( waits, std::uint64_t{ 64 } * workers ) << "the workers came back from waiting " << waits << " times after " << spreads << " spreads made while they were busy";
}
#endif // SWEATER_TEST_OVERRIDES_EVENTS

#if PSI_SWEATER_EXACT_WORKER_SELECTION && SWEATER_TEST_OVERRIDES_EVENTS
// A worker invited to a spread wakes the next ones before it joins, so the
// caller never waits for a worker that is still waking others. Here the one
// free worker is held up while it passes the wake on: had it joined first, the
// caller would wait as long at the end of its spread.
TEST( NestedSpread, ACallerDoesNotWaitForAWorkerThatIsWakingOthers )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 2 )
        GTEST_SKIP() << "needs at least two worker threads";

    for ( auto round{ 0 }; round < 5; ++round )
    {
        steady::duration took{};
        ASSERT_TRUE
        (
            with_workers_taken
            (
                work_shop, 1,
                []() noexcept {},
                [&]
                {
                    test_events::let_through = true;
                    std::this_thread::sleep_for( std::chrono::milliseconds{ 20 } ); // the free worker goes to sleep
                    test_events::hold_inviters.store( true, std::memory_order_release );
                    auto const start{ steady::now() };
                    work_shop.spread_the_sweat( 8, []( std::uint32_t, std::uint32_t ) noexcept { std::this_thread::sleep_for( std::chrono::milliseconds{ 2 } ); } );
                    took = steady::now() - start;
                    test_events::hold_inviters.store( false, std::memory_order_release );
                    test_events::let_through = false;
                }
            )
        ) << "round " << round;
        EXPECT_LT( took, test_events::hold_for / 2 ) << "the spread took " << std::chrono::duration_cast<std::chrono::milliseconds>( took ).count() << " ms, round " << round;
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// A spread that ran alone while the worker it invited was still on its way
// leaves the spreads after it in its slot to that worker: they invite nobody
// while its invite and the ticket are queued. Here the invited worker is held
// up while it passes the wake on, before it takes its invite, and the first
// spread waits in its chunks until it is.
TEST( NestedSpread, SpreadsAfterOneThatRanAloneInviteNobodyWhileItsInviteIsQueued )
{
    workers_do_not_spin const no_spin{};
    shop work_shop;
    if ( worker_threads( work_shop ) < 2 )
        GTEST_SKIP() << "needs at least two worker threads";

    constexpr std::uint32_t spreads_after{ 100 };
    for ( auto round{ 0 }; round < 5; ++round )
    {
        std::uint64_t invites{ 0 };
        ASSERT_TRUE
        (
            with_workers_taken
            (
                work_shop, 1,
                []() noexcept {},
                [&]
                {
                    if ( !stay_asleep( 1 ) ) // one that is awake would come without an invite
                        return;
                    test_events::let_through = true;
                    test_events::hold_inviters.store( true, std::memory_order_release );
                    auto const before{ test_events::invites_sent };
                    work_shop.spread_the_sweat( 8, []( std::uint32_t, std::uint32_t ) noexcept
                    {
                        static_cast<void>( wait_for( [] { return test_events::held.load( std::memory_order_acquire ) != 0; }, test_events::hold_for / 2 ) );
                    } );
                    for ( std::uint32_t spread{ 0 }; spread < spreads_after; ++spread )
                        work_shop.spread_the_sweat( 8, []( std::uint32_t, std::uint32_t ) noexcept {} );
                    invites = test_events::invites_sent - before;
                    test_events::hold_inviters.store( false, std::memory_order_release );
                    test_events::let_through = false;
                }
            )
        ) << "round " << round;
        EXPECT_EQ( invites, 1u ) << ( 1 + spreads_after ) << " spreads invited " << invites << " times, round " << round;
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// A spread that starts while the invite of the spread before it is still queued
// is run by all the free workers, wherever the invited one is by then. That
// worker stops, as if it had lost its core, until the second spread has begun:
//  - after it looked how many workers are wanted while the first spread was
//    open: the worker it woke has taken the ticket and sleeps again, so the
//    second spread has to queue its ticket, and invites a worker itself,
//  - after it looked when the first spread had ended: it woke nobody. The
//    ticket is still queued (unless the other worker woke for another reason),
//    the second spread invites nobody, and the invited worker has to wake the
//    other one as it joins,
//  - before it looks: it wakes the other one for the second spread, and not
//    once more after it joined, when that spread would wait for it.
TEST( NestedSpread, ASpreadThatStartsWhileAnInviteIsQueuedGetsAllFreeWorkers )
{
    workers_do_not_spin const no_spin{};
    shop work_shop;
    constexpr std::uint32_t free_workers{ 2 };
    if ( worker_threads( work_shop ) < free_workers + 1 )
        GTEST_SKIP() << "needs at least three worker threads";

    // When the invited worker looks how many workers are wanted.
    enum struct looks { while_the_first_is_open, after_the_first_ended, after_the_second_began };

    struct stops_t final : test_events::entry_stops
    {
        explicit stops_t( looks const when_it_looks ) noexcept : when{ when_it_looks } {}

        void item_taken() noexcept override
        {
            if ( when == looks::while_the_first_is_open )
                return;
            if ( ( when == looks::after_the_second_began ) && !stopped.exchange( true, std::memory_order_acq_rel ) )
            {
                stopped_with_an_item.store( std::this_thread::get_id(), std::memory_order_relaxed );
                wait_for( [ & ] { return second_began.load( std::memory_order_acquire ); } );
            }
            else
                wait_for( [ & ] { return first_ended.load( std::memory_order_acquire ); } );
        }
        void before_enters( bool const invited ) noexcept override
        {
            if ( stopped_with_an_item.load( std::memory_order_relaxed ) == std::this_thread::get_id() )
            {
                stopped_with_an_item.store( {}, std::memory_order_relaxed );
                stopped_the_ticket  .store( !invited, std::memory_order_relaxed );
            }
            if ( !invited )
                ticket_taken.store( true, std::memory_order_release );
            if ( invited && !stopped.exchange( true, std::memory_order_acq_rel ) )
                wait_for( [ & ] { return second_began.load( std::memory_order_acquire ); } );
            else // the first spread has to run alone
                wait_for( [ & ] { return first_ended.load( std::memory_order_acquire ); } );
        }

        looks const                  when;
        std::atomic<bool           > stopped             { false };
        std::atomic<bool           > ticket_taken        { false };
        std::atomic<bool           > first_ended         { false };
        std::atomic<bool           > second_began        { false };
        std::atomic<std::thread::id> stopped_with_an_item{};
        std::atomic<bool           > stopped_the_ticket  { false };
    }; // struct stops_t

    for ( auto round{ 0 }; round < 9; ++round )
    {
        auto const                 when        { static_cast<looks>( round % 3 ) };
        bool                       ready       { false };
        bool                       ticket_taken{ false };
        bool                       wrong_worker{ false };
        unsigned                   took_part   { 0     };
        std::uint64_t              invites     { 0     };
        std::atomic<std::uint64_t> most_invites{ 0     }; // by one worker, for the item that brought it to the second spread
        ASSERT_TRUE
        (
            with_workers_taken
            (
                work_shop, free_workers,
                []() noexcept {},
                [ & ]
                {
                    if ( !stay_asleep( free_workers ) )
                        return;
                    stops_t stops{ when };
                    auto const invited_stopped{ [ & ] { return stops.stopped.load( std::memory_order_acquire ); } };
                    test_events::stops.store( &stops, std::memory_order_release );
                    // From one frame, so that both spreads use the same slot.
                    work_shop.spread_the_sweat( 8, [ & ]( std::uint32_t, std::uint32_t ) noexcept
                    {
                        if ( when == looks::while_the_first_is_open )
                            wait_for( invited_stopped );
                    } );
                    stops.first_ended.store( true, std::memory_order_release );
                    ready        = wait_for( invited_stopped ) && stay_asleep( free_workers - 1 );
                    ticket_taken = stops.ticket_taken.load( std::memory_order_acquire );
                    thread_set threads;
                    auto const deadline{ steady::now() + std::chrono::seconds{ 5 } };
                    auto const before  { test_events::invites_sent };
                    auto const caller  { std::this_thread::get_id() };
                    work_shop.spread_the_sweat( 8, [ & ]( std::uint32_t, std::uint32_t ) noexcept
                    {
                        if ( std::this_thread::get_id() != caller )
                        {
                            auto const sent{ test_events::invites_sent - test_events::invites_sent_before_item };
                            auto       most{ most_invites.load( std::memory_order_relaxed ) };
                            while ( ( most < sent ) && !most_invites.compare_exchange_weak( most, sent, std::memory_order_relaxed ) ) {}
                        }
                        threads.add_current();
                        stops.second_began.store( true, std::memory_order_release );
                        wait_for( [ & ] { return threads.size() > free_workers; }, deadline - steady::now() );
                    } );
                    invites   = test_events::invites_sent - before;
                    took_part = threads.size();
                    // The workers may still be on their way out of the stops.
                    stay_asleep( free_workers );
                    wrong_worker = stops.stopped_the_ticket.load( std::memory_order_relaxed );
                    test_events::stops.store( nullptr, std::memory_order_release );
                }
            )
        ) << "round " << round;
        ASSERT_TRUE( ready ) << "round " << round;
        EXPECT_EQ( took_part, free_workers + 1 ) << "threads took part in the second spread, round " << round;
        // The other free worker woke too, and took the ticket before the invited
        // one took its invite: the second spread relies on nobody.
        if ( wrong_worker )
            continue;
        EXPECT_EQ( invites, ticket_taken ? 1u : 0u ) << "invites by the caller of the second spread, round " << round;
        if ( when == looks::after_the_second_began )
        {
            EXPECT_EQ( most_invites.load(), 1u ) << "times that a worker invited others for the second spread, round " << round;
        }
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// A worker that was busy when a spread started takes the spread's ticket once
// it is free. While seats are left it puts the ticket back and wakes the next
// workers before it joins, so the caller never waits for a worker that is
// waking others. Here the one free worker is busy with a fired item when the
// spread starts (so the spread has nobody to invite), is let go by the
// spread's first chunk, and is held up while it passes the wake on: had it
// joined first, the caller would wait as long at the end of its spread.
TEST( NestedSpread, ACallerDoesNotWaitForAWorkerThatCameByTheTicketWhileItWakesOthers )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 2 )
        GTEST_SKIP() << "needs at least two worker threads";

    // The fired item outlives the spread, so its flags outlive the rounds,
    // and each round waits for the item to finish before the next one
    // starts.
    std::atomic<bool> busy     { false };
    std::atomic<bool> let_go   { false };
    std::atomic<bool> fired    { false };
    std::atomic<bool> item_done{ false };
    for ( auto round{ 0 }; round < 5; ++round )
    {
        steady::duration took{};
        busy     .store( false, std::memory_order_relaxed );
        let_go   .store( false, std::memory_order_relaxed );
        fired    .store( false, std::memory_order_relaxed );
        item_done.store( false, std::memory_order_relaxed );
        ASSERT_TRUE
        (
            with_workers_taken
            (
                work_shop, 1,
                []() noexcept {},
                [&]
                {
                    test_events::let_through = true;
                    fired.store( work_shop.fire_and_forget( [&]() noexcept
                    {
                        busy.store( true, std::memory_order_release );
                        wait_for( [&] { return let_go.load( std::memory_order_acquire ); }, std::chrono::seconds{ 2 } );
                        item_done.store( true, std::memory_order_release );
                    } ), std::memory_order_relaxed );
                    wait_for( [&] { return busy.load( std::memory_order_acquire ); }, std::chrono::seconds{ 2 } );
                    test_events::hold_inviters.store( true, std::memory_order_release );
                    auto const start{ steady::now() };
                    work_shop.spread_the_sweat( 8, [&]( std::uint32_t, std::uint32_t ) noexcept
                    {
                        let_go.store( true, std::memory_order_release );
                        std::this_thread::sleep_for( std::chrono::milliseconds{ 2 } );
                    } );
                    took = steady::now() - start;
                    test_events::hold_inviters.store( false, std::memory_order_release );
                    test_events::let_through = false;
                }
            )
        ) << "round " << round;
        EXPECT_TRUE( wait_for( [&] { return item_done.load( std::memory_order_acquire ); }, std::chrono::seconds{ 4 } ) ) << "the fired item did not finish, round " << round;
        EXPECT_TRUE( fired.load( std::memory_order_relaxed ) && busy.load( std::memory_order_relaxed ) ) << "round " << round;
        EXPECT_LT( took, test_events::hold_for / 2 ) << "the spread took " << std::chrono::duration_cast<std::chrono::milliseconds>( took ).count() << " ms, round " << round;
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// A spread nested in one that can still seat every idle worker leaves the
// sleepers to the outer spread: it invites nobody at its start. It asks again
// after each of its chunks, and invites once the outer spread has nothing
// left. Counted, not timed: the wake of the pool (see propagate_spread_wake())
// brings workers either way.
TEST( NestedSpread, ANestedSpreadInvitesOnlyOnceTheSpreadAroundItCannotSeatTheIdleWorkers )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 3 )
        GTEST_SKIP() << "needs at least three worker threads";

    for ( auto round{ 0 }; round < 5; ++round )
    {
        std::uint64_t invites_at_start      { 0     };
        std::uint64_t invites_after_a_chunk { 0     };
        bool          outer_ran_out         { false };
        ASSERT_TRUE
        (
            with_workers_taken
            (
                work_shop, 1,
                [&]() noexcept
                {
                    // On a held worker, inside a chunk of the spread that holds
                    // the pool: an outer spread, with the one free worker as
                    // its other worker, and in its caller's first chunk a nested one.
                    constexpr std::uint32_t    outer_iterations{ 1024 };
                    std::atomic<std::uint32_t> outer_ran       { 0     };
                    std::atomic<bool         > inner_started   { false };
                    std::atomic<bool         > asked_again     { false };
                    auto const caller{ std::this_thread::get_id() };
                    bool       nested{ false };
                    work_shop.spread_the_sweat( outer_iterations, [ & ]( std::uint32_t const start, std::uint32_t const end ) noexcept
                    {
                        if ( ( std::this_thread::get_id() != caller ) || nested )
                        {
                            // Keep the outer spread open until the nested one started.
                            wait_for( [ & ] { return inner_started.load( std::memory_order_acquire ); }, std::chrono::seconds{ 5 } );
                            outer_ran.fetch_add( end - start, std::memory_order_release );
                            return;
                        }
                        nested = true;
                        auto const own   { end - start };
                        auto const before{ test_events::invites_sent };
                        auto       after_first_chunk{ before };
                        bool       first { true };
                        work_shop.spread_the_sweat( 256, [ & ]( std::uint32_t, std::uint32_t ) noexcept
                        {
                            if ( std::this_thread::get_id() != caller )
                            {
                                // Not only until the caller's first chunk ends: this
                                // thread could then take all the others before the
                                // caller asks again.
                                wait_for( [ & ] { return asked_again.load( std::memory_order_acquire ); }, std::chrono::seconds{ 5 } );
                                return;
                            }
                            if ( !std::exchange( first, false ) )
                            {
                                asked_again.store( true, std::memory_order_release );
                                return;
                            }
                            invites_at_start = test_events::invites_sent - before;
                            inner_started.store( true, std::memory_order_release );
                            // The outer spread runs out of chunks: the free worker takes the rest.
                            outer_ran_out = wait_for( [ & ] { return outer_ran.load( std::memory_order_acquire ) == outer_iterations - own; }, std::chrono::seconds{ 5 } );
                            after_first_chunk = test_events::invites_sent;
                        } );
                        invites_after_a_chunk = test_events::invites_sent - after_first_chunk;
                        outer_ran.fetch_add( own, std::memory_order_release );
                    } );
                },
                []() noexcept {}
            )
        ) << "round " << round;
        ASSERT_TRUE( outer_ran_out ) << "the outer spread did not run out of chunks, round " << round;
        EXPECT_EQ( invites_at_start, 0u ) << "the nested spread invited while the spread around it could seat every idle worker, round " << round;
        EXPECT_GT( invites_after_a_chunk, 0u ) << "the nested spread did not invite once the spread around it had nothing left, round " << round;
    }
    EXPECT_TRUE( settles( work_shop ) );
}

// A spread nested in one that is narrower than the idle set invites at its
// start: the outer spread cannot seat the sleepers, whether or not it is
// still open. The spreads start only once the free workers sleep, and the
// worker that the outer one wakes is held up as soon as it is awake. It would
// otherwise wake others (see propagate_spread_wake()), and these more: with few
// workers left idle the outer spread can use them all, and the nested one is
// right to invite nobody.
TEST( NestedSpread, ANestedSpreadInsideANarrowOneInvitesAtItsStart )
{
    workers_do_not_spin const no_spin{};
    shop work_shop;
    constexpr std::uint32_t free_workers{ 8 };
    if ( worker_threads( work_shop ) < free_workers + 2 )
        GTEST_SKIP() << "needs at least ten worker threads";

    for ( auto round{ 0 }; round < 5; ++round )
    {
        std::uint64_t invites_at_start{ 0     };
        bool          all_asleep      { false };
        ASSERT_TRUE
        (
            with_workers_taken
            (
                work_shop, free_workers,
                [&]() noexcept
                {
                    all_asleep = stay_asleep( free_workers );
                    test_events::hold_woken.store( true, std::memory_order_release );
                    bool nested{ false };
                    // The caller runs every chunk: no other worker gets that far.
                    work_shop.spread_the_sweat( 3, [ & ]( std::uint32_t, std::uint32_t ) noexcept
                    {
                        if ( std::exchange( nested, true ) )
                            return;
                        auto const before{ test_events::invites_sent };
                        work_shop.spread_the_sweat( 64, []( std::uint32_t, std::uint32_t ) noexcept {} );
                        invites_at_start = test_events::invites_sent - before;
                    } );
                    test_events::hold_woken.store( false, std::memory_order_release );
                },
                []() noexcept {}
            )
        ) << "round " << round;
        ASSERT_TRUE( all_asleep ) << "round " << round;
        EXPECT_GT( invites_at_start, 0u ) << "the nested spread waited for the narrow one around it, round " << round;
    }
    EXPECT_TRUE( settles( work_shop ) );
}
#endif // PSI_SWEATER_EXACT_WORKER_SELECTION && SWEATER_TEST_OVERRIDES_EVENTS

#if PSI_SWEATER_USE_CALLER_THREAD
// A thread outside the pool that spreads while every worker is taken does the
// work itself instead of waiting for the workers.
TEST( NestedSpread, AnOutsideCallerDoesNotWaitForABusyPool )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs a worker thread";

    auto const        iterations{ std::uint32_t{ 4096 } };
    iteration_counts  counts{ iterations };
    std::atomic<bool> finished        { false };
    std::atomic<bool> finished_in_time{ false };
    std::thread       caller;
    ASSERT_TRUE( settles( work_shop ) );
    auto const pool_was_taken
    {
        with_every_worker_taken
        (
            work_shop,
            []() noexcept {},
            [&]
            {
                caller = std::thread
                {
                    [&]
                    {
                        work_shop.spread_the_sweat( iterations, [&]( std::uint32_t const start, std::uint32_t const end ) noexcept
                        {
                            counts.ran( start, end );
                        } );
                        finished.store( true, std::memory_order_release );
                    }
                };
                finished_in_time.store( wait_for( [&] { return finished.load( std::memory_order_acquire ); }, std::chrono::seconds{ 5 } ), std::memory_order_release );
            }
        )
    };
    if ( caller.joinable() )
        caller.join(); // at the latest once the pool was let go
    ASSERT_TRUE( pool_was_taken );
    EXPECT_TRUE( finished_in_time.load() ) << "the spread waited for the workers to become free";
    EXPECT_EQ  ( counts.not_run_exactly_once(), 0u );
    EXPECT_TRUE( settles( work_shop ) );
}

#if PSI_SWEATER_EXACT_WORKER_SELECTION
// A caller that finds every worker busy claims more iterations at a time while
// nobody joins it, up to the shares of four participants (16 chunks): a spread
// of 64 iterations per participant then takes about one claim for every four
// participants instead of four claims per participant.
// The caller decides on that after its first chunk, from how long it has been
// alone (a preemption counts), so each spread is judged by what the caller
// itself decided: every spread in which it chose the larger claims must stay
// within the limit, and the spreads where it did not (a slowed down one) say
// nothing and are not counted.
TEST( NestedSpread, ACallerAloneOnABusyPoolClaimsFewerChunks )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs a worker thread";

    auto const participants{ static_cast<std::uint32_t>( work_shop.number_of_workers() ) };
    auto const iterations  { participants * 64 };
    // Chunk by chunk the spread has 5 chunks per participant (three halving
    // rounds and a last one of twice as many). Alone the caller takes its own
    // chunk of each halving round and then the rest of that round in
    // growing claims, so it makes at least two claims in each of those rounds
    // and one in the last: 7 however few participants there are.
    constexpr std::uint32_t claims_in_the_smallest_spread{ 7 };
    auto const              claims_allowed{ 2 * participants + claims_in_the_smallest_spread };
    if ( 5 * participants <= claims_allowed )
        GTEST_SKIP() << "with so few participants the claims cannot be told from chunk by chunk";
    constexpr unsigned wanted_spreads{ 10 }, least_spreads{ 3 }, most_attempts{ 300 };
#if !SWEATER_TEST_OVERRIDES_EVENTS
    // Without the shop's event the decision cannot be read: a spread whose
    // first chunk, from the call, took under half of the 5 us that the caller
    // allows itself surely was one in which it chose the larger claims.
    constexpr std::int64_t surely_short_ns{ 2500 };
#endif
    std::atomic<unsigned> judged         { 0 }; // spreads in which the caller took the larger claims
    std::atomic<unsigned> attempts_made  { 0 };
    std::atomic<unsigned> over_the_limit { 0 };
    std::atomic<unsigned> most_chunks    { 0 };
    std::atomic<unsigned> wrong_runs     { 0 };
    std::thread           caller;
    ASSERT_TRUE( settles( work_shop ) );
    auto const pool_was_taken
    {
        with_every_worker_taken
        (
            work_shop,
            []() noexcept {},
            [&]
            {
                caller = std::thread
                {
                    [&]
                    {
                        auto const caller_id{ std::this_thread::get_id() };
                        for ( auto attempt{ 0u }; ( attempt < most_attempts ) && ( judged.load() < wanted_spreads ); ++attempt )
                        {
                            iteration_counts           counts{ iterations };
                            std::atomic<std::uint32_t> chunks{ 0 };
                            std::atomic<bool>          alone { true };
                            std::atomic<std::int64_t>  first_chunk_end_ns{ 0 };
                            auto const                 called{ std::chrono::steady_clock::now() };
#if SWEATER_TEST_OVERRIDES_EVENTS
                            test_events::larger_claims_decided = false;
#endif
                            work_shop.spread_the_sweat( iterations, [&]( std::uint32_t const start, std::uint32_t const end ) noexcept
                            {
                                if ( std::this_thread::get_id() != caller_id )
                                    alone.store( false, std::memory_order_relaxed );
                                auto const first{ chunks.fetch_add( 1, std::memory_order_relaxed ) == 0 };
                                counts.ran( start, end );
                                if ( first )
                                    first_chunk_end_ns.store( std::chrono::duration_cast<std::chrono::nanoseconds>( std::chrono::steady_clock::now() - called ).count(), std::memory_order_relaxed );
                            } );
                            attempts_made.fetch_add( 1, std::memory_order_relaxed );
                            wrong_runs.fetch_add( counts.not_run_exactly_once() != 0, std::memory_order_relaxed );
#if SWEATER_TEST_OVERRIDES_EVENTS
                            auto const took_larger_claims{ test_events::larger_claims_decided && test_events::larger_claims };
#else
                            auto const took_larger_claims{ first_chunk_end_ns.load() < surely_short_ns };
#endif
                            if ( !alone.load() || !took_larger_claims ) // a worker that became free in the meantime may have joined
                                continue;
                            judged.fetch_add( 1, std::memory_order_relaxed );
                            auto const made{ chunks.load() };
                            if ( made > most_chunks.load( std::memory_order_relaxed ) )
                                most_chunks.store( made, std::memory_order_relaxed );
                            over_the_limit.fetch_add( made > claims_allowed, std::memory_order_relaxed );
                        }
                    }
                };
                caller.join();
            }
        )
    };
    ASSERT_TRUE( pool_was_taken );
    EXPECT_EQ( wrong_runs.load(), 0u ) << "an iteration did not run exactly once";
    EXPECT_EQ( over_the_limit.load(), 0u ) << "the caller claimed chunk by chunk although it decided on larger claims and nobody could join it; most chunks: " << most_chunks.load() << ", limit " << claims_allowed;
    RecordProperty( "spreads_judged", static_cast<int>( judged.load() ) );
    std::fprintf( stderr, "[   INFO   ] %u of %u spreads were alone with larger claims chosen (most chunks %u, limit %u)\n", judged.load(), attempts_made.load(), most_chunks.load(), claims_allowed );
    EXPECT_TRUE( settles( work_shop ) );
    if ( judged.load() < least_spreads )
        GTEST_SKIP() << "only " << judged.load() << " of " << attempts_made.load() << " spreads were run alone with larger claims chosen: the machine is too busy to tell";
}
#endif // PSI_SWEATER_EXACT_WORKER_SELECTION
#endif // PSI_SWEATER_USE_CALLER_THREAD

#if SWEATER_TEST_OVERRIDES_EVENTS
// Only a pool that knows which workers sleep does this.
#if PSI_SWEATER_EXACT_WORKER_SELECTION && ( defined( __x86_64__ ) || defined( __i386__ ) || defined( _M_X64 ) || defined( _M_IX86 ) ) && !defined( _M_ARM64EC )
// On x86, a spread that finds the whole pool asleep wakes every worker it has
// a seat for itself, so that they arrive together instead of one level of
// invites after the other.
TEST( NestedSpread, ASpreadOnASleepingPoolInvitesEverySeatAtOnce )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 2 )
        GTEST_SKIP() << "needs at least two worker threads";
    auto const iterations{ worker_threads( work_shop ) + unsigned{ PSI_SWEATER_USE_CALLER_THREAD } };
    for ( auto round{ 0 }; round < 3; ++round )
    {
        ASSERT_TRUE( settles( work_shop ) );
        std::this_thread::sleep_for( std::chrono::milliseconds{ 100 } ); // every worker goes to sleep
        auto const before{ test_events::invites_sent };
        work_shop.spread_the_sweat( iterations, []( std::uint32_t, std::uint32_t ) noexcept { std::this_thread::sleep_for( std::chrono::microseconds{ 500 } ); } );
        EXPECT_EQ( test_events::invites_sent - before, 1u ) << "round " << round;
        EXPECT_EQ( test_events::workers_invited, iterations - 1 ) << "round " << round;
    }
    EXPECT_TRUE( settles( work_shop ) );
}
#endif // PSI_SWEATER_EXACT_WORKER_SELECTION && x86

// While a worker runs, a spread invites one worker and the ones that come pass
// the wake on: here one worker is held by a fired item while the others sleep.
TEST( NestedSpread, ASpreadInvitesOneWorkerWhileAnotherRuns )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 3 )
        GTEST_SKIP() << "needs at least three worker threads";
    auto const iterations{ worker_threads( work_shop ) + unsigned{ PSI_SWEATER_USE_CALLER_THREAD } };
    for ( auto round{ 0 }; round < 3; ++round )
    {
        hardware_concurrency_t invited{ 0 };
        ASSERT_TRUE
        (
            with_workers_taken
            (
                work_shop, worker_threads( work_shop ) - 1,
                []() noexcept {},
                [&]
                {
                    std::this_thread::sleep_for( std::chrono::milliseconds{ 100 } ); // the free workers go to sleep
                    test_events::let_through = true;
                    work_shop.spread_the_sweat( iterations, []( std::uint32_t, std::uint32_t ) noexcept { std::this_thread::sleep_for( std::chrono::microseconds{ 500 } ); } );
                    test_events::let_through = false;
                    invited = test_events::workers_invited;
                }
            )
        ) << "round " << round;
        EXPECT_EQ( invited, 1u ) << "round " << round;
    }
    EXPECT_TRUE( settles( work_shop ) );
}
#endif // SWEATER_TEST_OVERRIDES_EVENTS

// number_of_items() counts every item that was fired and has not completed,
// also when there are more of them than hardware_concurrency_t can number (the
// type is 8 bits wide on Apple and on Arm outside Windows).
TEST( NestedSpread, NumberOfItemsCountsMoreItemsThanWorkers )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "no worker threads";
    std::uint32_t const items{ 300 };
    std::atomic<bool> release{ false };
    std::uint32_t fired{ 0 };
    for ( ; fired < items; ++fired )
    {
        if ( !work_shop.fire_and_forget( [&release]() noexcept { wait_for( [&] { return release.load( std::memory_order_acquire ); } ); } ) )
            break;
    }
    // None has completed: the ones that run wait for the release.
    auto const counted{ static_cast<std::uint32_t>( work_shop.number_of_items() ) };
    release.store( true, std::memory_order_release );
    ASSERT_EQ( fired, items );
    EXPECT_EQ( counted, items );
    EXPECT_TRUE( settles( work_shop ) );
}

// A caller whose own chunks are done while the other workers still run theirs,
// each of which spreads again, runs chunks of those nested spreads instead of
// only waiting (leapfrogging), and every leaf still runs once.
TEST( NestedSpread, ACallerThatWaitsRunsChunksOfSpreadsNestedInItsOwn )
{
#if !SWEATER_TEST_OVERRIDES_EVENTS || !PSI_SWEATER_EXACT_WORKER_SELECTION
    GTEST_SKIP() << "needs the shop's events and exact worker selection";
#else
    shop work_shop;
    if ( worker_threads( work_shop ) < 2 )
        GTEST_SKIP() << "needs at least two worker threads";
    auto const participants{ static_cast<std::uint32_t>( work_shop.number_of_workers() ) };
    constexpr std::uint32_t inner{ 32 };
    bool joined{ false };
    for ( int round{ 0 }; ( round < 20 ) && !joined; ++round )
    {
        iteration_counts  counts{ participants * inner };
        auto const        caller{ std::this_thread::get_id() };
        auto const        before{ test_events::leapfrogs };
        std::atomic<bool> worker_began{ false };
        work_shop.spread_the_sweat( participants, [ & ]( std::uint32_t const start, std::uint32_t const end ) noexcept
        {
            for ( auto i{ start }; i < end; ++i )
            {
                if ( std::this_thread::get_id() == caller ) // the caller's own chunks end as soon as another worker has taken one
                {
                    // A caller that is quicker than the wake-up of the others
                    // runs the whole spread alone and has nothing to leapfrog
                    // into: wait for a worker before ending the chunk.
                    wait_for( [ & ] { return worker_began.load( std::memory_order_acquire ); }, std::chrono::milliseconds{ 200 } );
                    counts.ran( i * inner, ( i + 1 ) * inner );
                    continue;
                }
                worker_began.store( true, std::memory_order_release );
                work_shop.spread_the_sweat( inner, [ &, i ]( std::uint32_t const b, std::uint32_t const e ) noexcept
                {
                    for ( auto j{ b }; j < e; ++j )
                    {
                        auto const until{ steady::now() + std::chrono::microseconds{ 200 } };
                        while ( steady::now() < until ) {}
                        counts.ran( i * inner + j, i * inner + j + 1 );
                    }
                } );
            }
        } );
        ASSERT_EQ( counts.not_run_exactly_once(), 0u ) << "round " << round;
        joined = test_events::leapfrogs > before;
    }
    EXPECT_TRUE( joined ) << "the waiting caller never ran a chunk of a nested spread";
    EXPECT_TRUE( settles( work_shop ) );
#endif
}

// Uneven trees of nested spreads, deeper than a worker's own slots, from
// several outside threads at once, so that every thread of the pool is busy
// and every caller that waits may join spreads nested in its own: all of them
// finish and every leaf runs once (a cycle of waits would hang here).
TEST( NestedSpread, WaitingCallersThatHelpNestedSpreadsFinishUnevenTrees )
{
    shop work_shop;
    struct tree
    {
        shop &             work_shop;
        iteration_counts & counts;

        void operator()( unsigned const level, std::uint32_t const prefix ) const noexcept
        {
            work_shop.spread_the_sweat( 3, [ &, level, prefix ]( std::uint32_t const start, std::uint32_t const end ) noexcept
            {
                for ( auto i{ start }; i < end; ++i )
                {
                    auto const index{ prefix * 3 + i };
                    if ( level == 1 )
                    {
                        auto const until{ steady::now() + std::chrono::microseconds{ ( index * 7919U ) % 23U } };
                        while ( steady::now() < until ) {}
                        counts.ran( index, index + 1 );
                    }
                    else
                        ( *this )( level - 1, index );
                }
            } );
        }
    };
    constexpr unsigned      levels { 6 };
    constexpr std::uint32_t leaves { 3 * 3 * 3 * 3 * 3 * 3 };
    constexpr int           callers{ 4 };
    std::atomic<std::uint32_t> wrong{ 0 };
    std::thread threads[ callers ];
    for ( auto & thread : threads )
    {
        thread = std::thread{ [ & ]
        {
            for ( int round{ 0 }; round < 10; ++round )
            {
                iteration_counts counts{ leaves };
                tree{ work_shop, counts }( levels, 0 );
                wrong.fetch_add( counts.not_run_exactly_once(), std::memory_order_relaxed );
            }
        } };
    }
    for ( auto & thread : threads )
        thread.join();
    EXPECT_EQ( wrong.load(), 0u );
    EXPECT_TRUE( settles( work_shop ) );
}

//------------------------------------------------------------------------------
} // namespace psi::sweater::generic
//------------------------------------------------------------------------------
