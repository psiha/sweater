//==============================================================================
// Spreads of the generic pool under conditions that nested_spread_test.cpp does
// not create: slots handed from one calling thread to another, callers that
// come and go, two shops whose spreads nest into each other, and a pool that
// is resized or destroyed right after spreads returned. Every caller's state
// of a spread is on its stack (see stack_spread in generic.cpp), so every test
// overwrites the stack after a spread returned and checks that no iteration
// ran after its spread returned and none was left out.
//==============================================================================

#include <psi/sweater/impls/generic.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>

//------------------------------------------------------------------------------
namespace psi::sweater::generic
{
//------------------------------------------------------------------------------

// Where the shop's events are weak symbols (see generic.cpp), a test counts how
// often a worker came back from waiting for work.
namespace
{
    using steady = std::chrono::steady_clock;

    template <typename Predicate>
    bool wait_for( Predicate const & predicate, steady::duration const timeout = std::chrono::seconds{ 30 } )
    {
        auto const deadline{ steady::now() + timeout };
        while ( !predicate() )
        {
            if ( steady::now() >= deadline )
                return false;
            std::this_thread::sleep_for( std::chrono::microseconds{ 200 } );
        }
        return true;
    }

    unsigned worker_threads( shop const & work_shop ) noexcept
    {
        return static_cast<unsigned>( work_shop.number_of_workers() ) - unsigned{ PSI_SWEATER_USE_CALLER_THREAD };
    }

    // Repetitions are multiplied by SPREAD_LIFETIME_SCALE (default 1) for long runs.
    unsigned scaled( unsigned const repetitions )
    {
        auto const scale{ std::getenv( "SPREAD_LIFETIME_SCALE" ) };
        return repetitions * ( scale ? std::max( 1, std::atoi( scale ) ) : 1 );
    }

    bool settles( shop const & work_shop ) { return wait_for( [&] { return work_shop.number_of_items() == 0; } ); }

    // What the spreads of one test saw go wrong.
    struct verdict
    {
        std::atomic<std::uint64_t> spreads        { 0 };
        std::atomic<std::uint64_t> after_return   { 0 }; // iterations run after their spread had returned
        std::atomic<std::uint64_t> wrong_when_done{ 0 }; // spreads that returned before every iteration had run once
    }; // struct verdict

    // One spread from a frame of its own (the state of the spread is at the
    // same stack address every time it is called from the same frame).
    BOOST_NOINLINE
    void checked_spread( shop & work_shop, std::uint32_t const iterations, verdict & result ) noexcept
    {
        std::atomic<std::uint32_t> ran     { 0     };
        std::atomic<bool         > returned{ false };
        work_shop.spread_the_sweat( iterations, [&]( std::uint32_t const start, std::uint32_t const end ) noexcept
        {
            if ( returned.load( std::memory_order_acquire ) )
                result.after_return.fetch_add( 1, std::memory_order_relaxed );
            ran.fetch_add( end - start, std::memory_order_relaxed );
        } );
        if ( ran.load( std::memory_order_relaxed ) != iterations )
            result.wrong_when_done.fetch_add( 1, std::memory_order_relaxed );
        returned.store( true, std::memory_order_release );
        result.spreads.fetch_add( 1, std::memory_order_relaxed );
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

    // Keeps the pool alternating between taken and free until stopped: the
    // entries that spreads queue while it is taken are picked up, long after
    // their spreads returned, when it is let go.
    class pulsing_load
    {
    public:
        explicit pulsing_load( shop & work_shop )
            :
            thread_{ [ this, &work_shop ]
            {
                auto const everyone{ static_cast<std::uint32_t>( work_shop.number_of_workers() ) };
                while ( !stop_.load( std::memory_order_acquire ) )
                {
                    work_shop.spread_the_sweat( everyone, []( std::uint32_t, std::uint32_t ) noexcept
                    {
                        std::this_thread::sleep_for( std::chrono::microseconds{ 300 } );
                    } );
                    std::this_thread::sleep_for( std::chrono::microseconds{ 100 } );
                }
            } }
        {}
        ~pulsing_load() { stop_.store( true, std::memory_order_release ); thread_.join(); }

    private:
        std::atomic<bool> stop_{ false };
        std::thread       thread_;
    }; // class pulsing_load

    void expect_clean( verdict const & result )
    {
        EXPECT_GT( result.spreads        .load(), 0u );
        EXPECT_EQ( result.after_return   .load(), 0u ) << "iterations ran after their spread had returned";
        EXPECT_EQ( result.wrong_when_done.load(), 0u ) << "spreads returned before all their iterations had run";
    }
} // anonymous namespace

// More calling threads than the shop has slots for them, each of which makes a
// few spreads and exits, to be replaced by a new thread: a slot is used by one
// thread after another, each with its state at a different address, while the
// entries that earlier users of the slot left queued are still being picked up.
TEST( SpreadLifetime, ASlotPassedFromCallerToCallerNeverLeadsToAnEarlierCallersStack )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 1 )
        GTEST_SKIP() << "needs a worker thread";

    constexpr unsigned      callers_at_once{ 64 + 16 };
    auto const              generations    { scaled( 6 ) };
    constexpr std::uint32_t spreads        { 150     };
    verdict result;
    {
        pulsing_load const load{ work_shop };
        for ( unsigned generation{ 0 }; generation < generations; ++generation )
        {
            std::vector<std::thread> callers;
            for ( unsigned caller{ 0 }; caller < callers_at_once; ++caller )
            {
                callers.emplace_back( [ &, caller ]
                {
                    for ( std::uint32_t spread{ 0 }; spread < spreads; ++spread )
                    {
                        checked_spread( work_shop, 16 + ( ( caller + spread ) % 64 ), result );
                        scribble_over_the_stack();
                    }
                } );
            }
            for ( auto & caller : callers )
                caller.join();
        }
    }
    expect_clean( result );
    EXPECT_TRUE( settles( work_shop ) ) << work_shop.number_of_items() << " items left in the shop";
}

namespace
{
    // A spread whose iterations each spread again, levels deep, alternating
    // between two shops; a leaf is a checked spread.
    struct alternating_nest
    {
        shop    & first ;
        shop    & second;
        verdict & result;

        void operator()( unsigned const level ) const noexcept
        {
            auto & here{ ( level % 2 ) ? first : second };
            if ( level == 0 )
            {
                checked_spread( here, 8, result );
                scribble_over_the_stack();
                return;
            }
            std::atomic<std::uint32_t> ran{ 0 };
            here.spread_the_sweat( 3, [ &, level ]( std::uint32_t const start, std::uint32_t const end ) noexcept
            {
                for ( auto i{ start }; i < end; ++i )
                    ( *this )( level - 1 );
                ran.fetch_add( end - start, std::memory_order_relaxed );
            } );
            if ( ran.load( std::memory_order_relaxed ) != 3 )
                result.wrong_when_done.fetch_add( 1, std::memory_order_relaxed );
            scribble_over_the_stack();
        }
    }; // struct alternating_nest
} // anonymous namespace

// A worker of one shop is an outside caller of the other: spreads that nest
// from shop to shop and back use, on one thread, a slot of its own shop at one
// depth and a shared slot of the other shop at the next.
TEST( SpreadLifetime, SpreadsOfTwoShopsNestIntoEachOther )
{
    shop first, second;
    if ( worker_threads( first ) < 1 )
        GTEST_SKIP() << "needs a worker thread";

    verdict result;
    alternating_nest const nest{ first, second, result };
    for ( auto round{ 0u }; round < scaled( 30 ); ++round )
    {
        std::atomic<unsigned> done{ 0 };
        // From a worker of each shop and from a thread that is a worker of neither, all at once.
        first .fire_and_forget( [ & ]() noexcept { nest( 5 ); done.fetch_add( 1, std::memory_order_release ); } );
        second.fire_and_forget( [ & ]() noexcept { nest( 5 ); done.fetch_add( 1, std::memory_order_release ); } );
        nest( 4 );
        ASSERT_TRUE( wait_for( [ & ] { return done.load( std::memory_order_acquire ) == 2; } ) ) << "round " << round;
    }
    expect_clean( result );
    EXPECT_TRUE( settles( first  ) ) << first .number_of_items() << " items left in the first shop";
    EXPECT_TRUE( settles( second ) ) << second.number_of_items() << " items left in the second shop";
}

// Workers that spread at every depth they have a slot for, and deeper, over
// and over, while the pool alternates between taken and free: the tickets of
// a worker's slots sit on its own queue and are picked up by whoever gets
// there, also while that worker is in a later spread at the same depth.
TEST( SpreadLifetime, WorkersSpreadingAtEveryDepthNeverLeadToAStackThatWasLeft )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 2 )
        GTEST_SKIP() << "needs at least two worker threads";

    verdict result;
    struct nest
    {
        shop    & work_shop;
        verdict & result;
        void operator()( unsigned const level ) const noexcept
        {
            if ( level == 0 )
            {
                checked_spread( work_shop, 24, result );
                scribble_over_the_stack();
                return;
            }
            std::atomic<std::uint32_t> ran{ 0 };
            work_shop.spread_the_sweat( 2, [ &, level ]( std::uint32_t const start, std::uint32_t const end ) noexcept
            {
                for ( auto i{ start }; i < end; ++i )
                    ( *this )( level - 1 );
                ran.fetch_add( end - start, std::memory_order_relaxed );
            } );
            if ( ran.load( std::memory_order_relaxed ) != 2 )
                result.wrong_when_done.fetch_add( 1, std::memory_order_relaxed );
            scribble_over_the_stack();
        }
    } const spread{ work_shop, result };

    {
        pulsing_load const load{ work_shop };
        auto const tasks{ std::min( worker_threads( work_shop ), 8u ) };
        for ( auto round{ 0u }; round < scaled( 40 ); ++round )
        {
            std::atomic<unsigned> done{ 0 };
            for ( unsigned task{ 0 }; task < tasks; ++task )
                work_shop.fire_and_forget( [ &, task ]() noexcept { spread( 1 + ( task % 6 ) ); done.fetch_add( 1, std::memory_order_release ); } );
            spread( 5 ); // and from outside, deeper than the tasks' first levels
            ASSERT_TRUE( wait_for( [ & ] { return done.load( std::memory_order_acquire ) == tasks; } ) ) << "round " << round;
        }
    }
    expect_clean( result );
    EXPECT_TRUE( settles( work_shop ) ) << work_shop.number_of_items() << " items left in the shop";
}

// A worker that spreads from inside a piece of its own spread uses a slot of
// its own for the inner spread: the inner spread returns while a helper of the
// outer one is still inside a piece (here: one that waits for the inner spread
// to return), and the outer spread stays open to helpers afterwards.
TEST( SpreadLifetime, ANestedSpreadOfTheCallerDoesNotWaitForTheHelpersOfTheSpreadAroundIt )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 2 )
        GTEST_SKIP() << "needs at least two worker threads";

    unsigned tested{ 0 };
    for ( auto round{ 0u }; ( round < scaled( 200 ) ) && ( tested < scaled( 20 ) ); ++round )
    {
        ASSERT_TRUE( settles( work_shop ) );
        std::atomic<bool> helper_started{ false };
        std::atomic<bool> inner_done    { false };
        std::atomic<bool> helper_waited_in_vain{ false };
        std::atomic<bool> done          { false };
        work_shop.fire_and_forget( [ & ]() noexcept
        {
            auto const caller{ std::this_thread::get_id() };
            work_shop.spread_the_sweat( 2, [ & ]( std::uint32_t, std::uint32_t ) noexcept
            {
                if ( std::this_thread::get_id() == caller )
                {
                    if ( inner_done.load( std::memory_order_acquire ) )
                        return; // the caller's second piece: no helper turned up
                    if ( wait_for( [ & ] { return helper_started.load( std::memory_order_acquire ); }, std::chrono::milliseconds{ 500 } ) )
                        work_shop.spread_the_sweat( 64, []( std::uint32_t, std::uint32_t ) noexcept {} );
                    inner_done.store( true, std::memory_order_release );
                }
                else
                {
                    helper_started.store( true, std::memory_order_release );
                    if ( !wait_for( [ & ] { return inner_done.load( std::memory_order_acquire ); }, std::chrono::seconds{ 5 } ) )
                        helper_waited_in_vain.store( true, std::memory_order_release );
                }
            } );
            done.store( true, std::memory_order_release );
        } );
        ASSERT_TRUE( wait_for( [ & ] { return done.load( std::memory_order_acquire ); } ) ) << "round " << round;
        ASSERT_FALSE( helper_waited_in_vain.load() ) << "the inner spread did not return while a helper of the outer one was in a piece, round " << round;
        tested += helper_started.load();
    }
    EXPECT_GT( tested, 0u ) << "no round had a helper in the outer spread: the test did not test what it says";
    EXPECT_TRUE( settles( work_shop ) ) << work_shop.number_of_items() << " items left in the shop";
}

// The number of threads is changed right after spreads returned, while what
// they queued (a ticket, invites on their way to workers that have not woken
// yet) may still be there and helpers may still be on their way out.
TEST( SpreadLifetime, ThePoolIsResizedRightAfterSpreads )
{
    shop work_shop;
    auto const full{ static_cast<unsigned>( work_shop.number_of_workers() ) };
    if ( full < 3 )
        GTEST_SKIP() << "needs at least three threads";

    verdict result;
    unsigned const sizes[]{ 2, full, 3, 1, full, full - 1, 2, 1, full };
    for ( auto round{ 0u }; round < scaled( 60 ); ++round )
    {
        for ( auto const size : sizes )
        {
            for ( auto spread{ 0 }; spread < 3; ++spread )
            {
                checked_spread( work_shop, 4 * full, result );
                scribble_over_the_stack();
            }
            work_shop.set_max_allowed_threads( static_cast<hardware_concurrency_t>( size ) );
            ASSERT_EQ( static_cast<unsigned>( work_shop.number_of_workers() ), size );
        }
    }
    expect_clean( result );
    EXPECT_TRUE( settles( work_shop ) ) << work_shop.number_of_items() << " items left in the shop";
}

// A shop is destroyed right after several threads spread on it while its
// workers were busy with fired items: the entries of those spreads are still
// queued, and name slots that the shop is about to free.
TEST( SpreadLifetime, AShopIsDestroyedWithEntriesOfReturnedSpreadsQueued )
{
    verdict result;
    for ( auto round{ 0u }; round < scaled( 150 ); ++round )
    {
        std::atomic<unsigned> fired_done{ 0 };
        unsigned              fired     { 0 };
        {
            shop work_shop;
            if ( worker_threads( work_shop ) < 1 )
                GTEST_SKIP() << "needs a worker thread";
            fired = worker_threads( work_shop );
            for ( unsigned item{ 0 }; item < fired; ++item )
            {
                work_shop.fire_and_forget( [ & ]() noexcept
                {
                    std::this_thread::sleep_for( std::chrono::microseconds{ 500 } );
                    fired_done.fetch_add( 1, std::memory_order_release );
                } );
            }
            std::vector<std::thread> callers;
            for ( unsigned caller{ 0 }; caller < 4; ++caller )
            {
                callers.emplace_back( [ & ]
                {
                    for ( auto spread{ 0 }; spread < 20; ++spread )
                    {
                        checked_spread( work_shop, 64, result );
                        scribble_over_the_stack();
                    }
                } );
            }
            for ( auto & caller : callers )
                caller.join();
        } // the shop goes with whatever is still queued
        EXPECT_EQ( fired_done.load(), fired ) << "round " << round;
    }
    expect_clean( result );
}

// What the helpers of a spread wrote is the caller's to read once the spread
// returned, without any synchronisation of the caller's own: the results here
// are plain memory, so that a tool that tracks what happens before what
// (ThreadSanitizer) sees whether the spread orders every helper's last write
// before its return - also the writes of helpers that left long before the
// last one, and those of helpers that were done before the caller was.
TEST( SpreadLifetime, WhatTheHelpersWroteIsTheCallersToReadOnceTheSpreadReturned )
{
    shop work_shop;
    if ( worker_threads( work_shop ) < 2 )
        GTEST_SKIP() << "needs at least two worker threads";

    constexpr std::uint32_t iterations{ 256 };
    std::uint64_t           wrong     { 0   };
    auto const              caller    { std::this_thread::get_id() };
    for ( auto round{ 0u }; round < scaled( 300 ); ++round )
    {
        std::vector<std::uint64_t> results( iterations, 0 );
        // Odd rounds: the caller is done first and waits for the helpers.
        // Even rounds: the helpers are done before the caller is.
        auto const helpers_linger{ ( round % 2 ) != 0 };
        work_shop.spread_the_sweat( iterations, [ & ]( std::uint32_t const start, std::uint32_t const end ) noexcept
        {
            for ( auto i{ start }; i < end; ++i )
                results[ i ] = std::uint64_t{ i } + 1 + round;
            if ( ( std::this_thread::get_id() != caller ) == helpers_linger )
                std::this_thread::sleep_for( std::chrono::microseconds{ 50 } );
        } );
        for ( std::uint32_t i{ 0 }; i < iterations; ++i )
            wrong += ( results[ i ] != std::uint64_t{ i } + 1 + round );
    }
    EXPECT_EQ( wrong, 0u ) << "iterations whose result the caller did not find after the spread";
    EXPECT_TRUE( settles( work_shop ) ) << work_shop.number_of_items() << " items left in the shop";
}

//------------------------------------------------------------------------------
} // namespace psi::sweater::generic
//------------------------------------------------------------------------------
