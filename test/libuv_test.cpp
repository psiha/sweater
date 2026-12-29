#include <psi/sweater/impls/libuv.hpp>
#include <psi/sweater/dispatch_tracking.hpp>

#include "dispatch_contract.hpp"
#include "test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace
{

struct loop_guard
{
    uv_loop_t loop{};
    bool      ok{ false };

    loop_guard() noexcept { ok = uv_loop_init( &loop ) == 0; }

    ~loop_guard() noexcept
    {
        if ( !ok )
        {
            return;
        }
        drain();
        uv_loop_close( &loop );
    }

    void drain() noexcept
    {
        while ( uv_loop_alive( &loop ) )
        {
            (void)uv_run( &loop, UV_RUN_ONCE );
        }
    }

    [[ nodiscard ]] uv_loop_t * get() noexcept { return ok ? &loop : nullptr; }
};

// Declare AFTER a loop_guard: destruction order then unbinds (closing the
// shop's async bridge handle) before the guard drains and closes the loop.
struct bound_shop
{
    psi::sweater::libuv::shop shop;

    explicit bound_shop( loop_guard & runner ) noexcept
    {
        if ( auto * const loop{ runner.get() } )
        {
            shop.bind_loop( loop );
        }
    }

    ~bound_shop() noexcept { shop.unbind_loop(); }

    psi::sweater::libuv::shop * operator->() noexcept { return &shop; }
};

// A coroutine that starts at once and that nobody awaits.
using psi::sweater::test::detached;

detached hop( psi::sweater::libuv::shop & shop, std::uint32_t const hops, std::thread::id & resumed_on, std::atomic<std::uint32_t> & finished )
{
    for ( std::uint32_t i{ 0 }; i < hops; ++i )
        co_await shop.schedule();
    resumed_on = std::this_thread::get_id();
    finished.fetch_add( 1, std::memory_order_release );
}

void count_the_call( void * const context ) noexcept
{
    static_cast<std::atomic<std::uint32_t> *>( context )->fetch_add( 1, std::memory_order_release );
}

struct spread_run
{
    explicit spread_run( std::uint32_t const iterations ) : hits( iterations ) {}

    std::vector<std::atomic<std::uint32_t>> hits;
    std::uint32_t                           seen_at_resume{ 0 };
    std::atomic<std::uint32_t>              resumed{ 0 };
};

detached await_spread( psi::sweater::libuv::shop & shop, spread_run & run )
{
    co_await shop.spread_async( static_cast<std::uint32_t>( run.hits.size() ), [ &run ]( std::uint32_t const begin, std::uint32_t const end ) noexcept
    {
        for ( auto i{ begin }; i < end; ++i )
            run.hits[ i ].fetch_add( 1, std::memory_order_relaxed );
    } );
    for ( auto const & hit : run.hits )
        run.seen_at_resume += hit.load( std::memory_order_relaxed );
    run.resumed.fetch_add( 1, std::memory_order_release );
}

void expect_one_run( spread_run const & run )
{
    ASSERT_EQ( run.resumed.load( std::memory_order_acquire ), 1u );
    EXPECT_EQ( run.seen_at_resume, run.hits.size() );
    for ( auto const & hit : run.hits )
        ASSERT_EQ( hit.load(), 1u );
}

using mixed_results = std::tuple<int, std::monostate, std::string>;

detached await_when_all( psi::sweater::libuv::shop & shop, mixed_results & values, std::string & caught, std::atomic<std::uint32_t> & finished )
{
    values = co_await shop.when_all
    (
        []() noexcept { return 42; },
        []() noexcept {},
        []() { return std::string{ "forty-two" }; }
    );
    try
    {
        co_await shop.when_all( []() noexcept {}, []() { throw std::runtime_error{ "boom" }; } );
    }
    catch ( std::runtime_error const & error )
    {
        caught = error.what();
    }
    finished.fetch_add( 1, std::memory_order_release );
}

} // namespace

static_assert( psi::sweater::raw_submitter<psi::sweater::libuv::shop> );

namespace
{
    template <bool nothrow_move>
    struct movable_work
    {
        movable_work() = default;
        movable_work( movable_work && ) noexcept( nothrow_move ) { if constexpr ( !nothrow_move ) throw std::runtime_error{ "move" }; }
        void operator()() const noexcept {}
    }; // struct movable_work

    template <bool nothrow_move>
    constexpr bool fires_noexcept{ noexcept( std::declval<psi::sweater::libuv::shop &>().fire_and_forget( movable_work<nothrow_move>{} ) ) };
    static_assert(  fires_noexcept<true > );
    static_assert( !fires_noexcept<false> );
} // anonymous namespace

// An exception from the move of the work reaches the caller, and the work is not
// counted.
TEST( SweaterLibuv, FiringWorkThatThrowsWhenMovedThrows )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );
    bound_shop bound{ runner };

    EXPECT_THROW( (void)bound.shop.fire_and_forget( movable_work<false>{}                        ), std::runtime_error );
    EXPECT_THROW( (void)bound.shop.fire_with_after( movable_work<false>{}, movable_work<true>{} ), std::runtime_error );
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

// A shop that is not bound to a loop (also when bind_loop() failed) refuses the work.
TEST( SweaterLibuv, FiringWithoutALoopIsRefused )
{
    psi::sweater::libuv::shop shop;
    EXPECT_FALSE( shop.fire_and_forget( []() noexcept {}                   ) );
    EXPECT_FALSE( shop.fire_with_after( []() noexcept {}, []() noexcept {} ) );
    psi::sweater::test::check_refused_dispatch( shop );
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

TEST( SweaterLibuv, DispatchReturnsWhatTheWorkReturnsOrThrows )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );
    bound_shop bound{ runner };
    psi::sweater::test::check_dispatch( bound.shop );
    runner.drain();
}

namespace
{
    // Tells, late, that the shop has destroyed the work.
    struct slow_to_destroy
    {
        explicit slow_to_destroy( std::atomic<int> & counter ) noexcept : alive{ &counter } { ++*alive; }
        slow_to_destroy( slow_to_destroy && other ) noexcept : alive{ other.alive } { ++*alive; }
        ~slow_to_destroy() noexcept
        {
            std::this_thread::sleep_for( std::chrono::milliseconds{ 20 } );
            --*alive;
        }
        std::atomic<int> * alive;
    };
} // namespace

// The loop's own thread waits for fired work, before it unbinds the shop: the loop
// does not run meanwhile.
TEST( SweaterLibuv, TheLoopThreadCanWaitForFiredWork )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );
    std::atomic<int> runs { 0 };
    std::atomic<int> alive{ 0 };
    bound_shop bound{ runner };
    for ( int i{ 0 }; i < 8; ++i )
        ASSERT_TRUE( bound.shop.fire_and_forget( [ &runs, capture = slow_to_destroy{ alive } ]() noexcept { ++runs; } ) );
    EXPECT_TRUE( psi::sweater::detail::wait_until_idle( std::chrono::seconds{ 10 } ) );
    EXPECT_EQ( runs , 8 );
    EXPECT_EQ( alive, 0 );
    runner.drain();
}

// What fire_with_after() holds is gone, too, once nothing is in flight.
TEST( SweaterLibuv, FireWithAfter_IsCountedUntilItIsDestroyed )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );
    std::atomic<int>  alive       { 0     };
    std::atomic<int>  left_at_idle{ -1    };
    bound_shop bound{ runner };
    ASSERT_TRUE( bound.shop.fire_with_after( [ capture = slow_to_destroy{ alive } ]() noexcept {}, []() noexcept {} ) );
    std::thread waiter{ [ & ]
    {
        EXPECT_TRUE( psi::sweater::detail::wait_until_idle( std::chrono::seconds{ 10 } ) );
        left_at_idle = alive.load();
    } };
    runner.drain();
    waiter.join();
    EXPECT_EQ( left_at_idle, 0 );
}

TEST( SweaterLibuv, SpreadsWorkThatChangesItsOwnState )
{
    psi::sweater::libuv::shop shop; // without a loop: on the caller
    unsigned calls{ 0 };
    shop.spread_the_sweat( 1, [ &calls, own = 0U ]( auto, auto ) mutable noexcept { ++own; calls += own; } );
    EXPECT_EQ( calls, 1u );
}

TEST( SweaterLibuv, PriorityAndAffinityCannotBeSet )
{
    psi::sweater::libuv::shop shop;
    EXPECT_FALSE( shop.set_priority( psi::thrd_lite::priority::low                ) );
    EXPECT_FALSE( shop.set_affinity( psi::sweater::libuv::shop::cpu_affinity_mask{} ) );
}

TEST( SweaterLibuv, Schedule_WithoutALoopStaysOnTheCaller )
{
    psi::sweater::libuv::shop shop;

    std::atomic<std::uint32_t> calls{ 0 };
    EXPECT_FALSE( shop.submit_raw<&count_the_call>( &calls ) );
    EXPECT_EQ( calls.load(), 0u );

    std::thread::id resumed_on;
    hop( shop, 3, resumed_on, calls );
    EXPECT_EQ( calls.load(), 1u );
    EXPECT_EQ( resumed_on, std::this_thread::get_id() );
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

TEST( SweaterLibuv, Schedule_MovesTheCoroutineFromTheLoopThreadToThePool )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );
    bound_shop bound{ runner };

    std::thread::id resumed_on;
    std::atomic<std::uint32_t> finished{ 0 };
    hop( bound.shop, 1, resumed_on, finished );
    runner.drain();
    ASSERT_EQ( finished.load( std::memory_order_acquire ), 1u );
    EXPECT_NE( resumed_on, std::this_thread::get_id() );
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

// Every hop after the first comes from a pool worker and so goes through the
// loop thread. Nothing else keeps the loop alive: a hop that the shop lost
// track of would leave its coroutine unfinished once the loop returns.
TEST( SweaterLibuv, Schedule_HopsFromPoolWorkersAllFinish )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );
    bound_shop bound{ runner };

    constexpr std::uint32_t coroutines{ 64 };
    std::thread::id resumed_on[ coroutines ];
    std::atomic<std::uint32_t> finished{ 0 };
    for ( auto & thread : resumed_on )
        hop( bound.shop, 50, thread, finished );
    runner.drain();
    EXPECT_EQ( finished.load( std::memory_order_acquire ), coroutines );
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

TEST( SweaterLibuv, Schedule_FromWorkThatThePoolIsRunning )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );
    bound_shop bound{ runner };
    auto & shop{ bound.shop };

    std::thread::id resumed_on;
    std::atomic<std::uint32_t> finished{ 0 };
    ASSERT_TRUE( shop.fire_and_forget( [&]() noexcept { hop( shop, 1, resumed_on, finished ); } ) );
    runner.drain();
    EXPECT_EQ( finished.load( std::memory_order_acquire ), 1u );
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

// The calls that chunks of a spread hand over from pool workers are on the pool
// once the spread returns to the loop thread: they run although the loop does not
// turn.
TEST( SweaterLibuv, SubmitRaw_FromAChunkOfASpreadOfTheLoopThread )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );
    bound_shop bound{ runner };
    auto & shop{ bound.shop };

    auto const loop_thread{ std::this_thread::get_id() };
    std::atomic<bool>          worker_has_a_chunk{ false };
    std::atomic<std::uint32_t> calls{ 0 };
    bool queued{ false };
    shop.spread_the_sweat( 2, [&]( auto, auto ) noexcept
    {
        if ( std::this_thread::get_id() == loop_thread )
        {
            worker_has_a_chunk.wait( false );
        }
        else
        {
            queued = shop.submit_raw<&count_the_call>( &calls );
            worker_has_a_chunk.store( true );
            worker_has_a_chunk.notify_all();
        }
    } );

    auto const deadline{ std::chrono::steady_clock::now() + std::chrono::seconds{ 10 } };
    while ( calls.load( std::memory_order_acquire ) == 0 && std::chrono::steady_clock::now() < deadline )
        std::this_thread::yield();
    EXPECT_TRUE( queued );
    EXPECT_EQ( calls.load(), 1u );
    runner.drain();
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

TEST( SweaterLibuv, SubmitRaw_FromAThreadOfItsOwn )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );
    bound_shop bound{ runner };

    // Keeps the loop alive, as the shop's own wake up handle does not.
    uv_idle_t keep_alive;
    ASSERT_EQ( uv_idle_init ( runner.get(), &keep_alive ), 0 );
    ASSERT_EQ( uv_idle_start( &keep_alive, []( uv_idle_t * ) {} ), 0 );

    std::atomic<std::uint32_t> calls{ 0 };
    bool queued{ false };
    std::thread{ [&] { queued = bound.shop.submit_raw<&count_the_call>( &calls ); } }.join();
    EXPECT_TRUE( queued );
    while ( queued && calls.load( std::memory_order_acquire ) == 0 )
        (void)uv_run( runner.get(), UV_RUN_NOWAIT );

    uv_close( reinterpret_cast<uv_handle_t *>( &keep_alive ), nullptr );
    runner.drain();
    EXPECT_EQ( calls.load(), 1u );
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

TEST( SweaterLibuv, SpreadAsync_WithoutALoopRunsOnTheCaller )
{
    psi::sweater::libuv::shop shop;
    spread_run run{ 1000 };
    await_spread( shop, run );
    expect_one_run( run );
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

TEST( SweaterLibuv, SpreadAsync_FromTheLoopThread )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );
    bound_shop bound{ runner };

    for ( std::uint32_t const iterations : { 0u, 1u, 2u, 7u, 1000u, 100'003u } )
    {
        spread_run run{ iterations };
        await_spread( bound.shop, run );
        runner.drain();
        expect_one_run( run );
    }
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

// Spreads awaited from pool workers (the work of a fired call and the chunks of
// a blocking spread) reach the pool through the loop thread.
TEST( SweaterLibuv, SpreadAsync_FromPoolWorkers )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );
    bound_shop bound{ runner };
    auto & shop{ bound.shop };

    spread_run fired{ 1000 };
    ASSERT_TRUE( shop.fire_and_forget( [&]() noexcept { await_spread( shop, fired ); } ) );
    runner.drain();
    expect_one_run( fired );

    std::deque<spread_run> runs;
    constexpr std::uint32_t coroutines{ 32 };
    for ( std::uint32_t i{ 0 }; i < coroutines; ++i )
        runs.emplace_back( 129u );
    shop.spread_the_sweat( coroutines, [&]( std::uint32_t const begin, std::uint32_t const end ) noexcept
    {
        for ( auto i{ begin }; i < end; ++i )
            await_spread( shop, runs[ i ] );
    } );
    runner.drain();
    for ( auto const & run : runs )
        expect_one_run( run );
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

TEST( SweaterLibuv, WhenAll_ReturnsResultsAndRethrows )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );
    bound_shop bound{ runner };

    mixed_results values;
    std::string caught;
    std::atomic<std::uint32_t> finished{ 0 };
    await_when_all( bound.shop, values, caught, finished );
    runner.drain();
    ASSERT_EQ( finished.load( std::memory_order_acquire ), 1u );
    EXPECT_EQ( std::get<0>( values ), 42 );
    EXPECT_EQ( std::get<2>( values ), "forty-two" );
    EXPECT_EQ( caught, "boom" );
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

TEST( SweaterLibuv, DispatchLiteIntoASlot )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );
    bound_shop bound{ runner };

    psi::thrd_lite::result_slot<int> number;
    for ( int value{ 0 }; value < 100; ++value )
    {
        bound.shop.dispatch_lite( number, [ value ]() noexcept { return value; } );
        ASSERT_EQ( number.get(), value ); // the loop thread may wait: a worker runs the work
    }
    bound.shop.dispatch_lite( number, []() -> int { throw std::runtime_error{ "boom" }; } );
    EXPECT_THROW( number.get(), std::runtime_error );
    runner.drain();
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

TEST( SweaterLibuv, SpreadTheSweat_ParallelChunks )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );

    bound_shop bound{ runner };
    auto & shop{ bound.shop };

    std::atomic<std::uint32_t> sum{ 0 };
    EXPECT_TRUE( shop.spread_the_sweat(
        1000,
        [&]( auto const start, auto const end ) noexcept
        {
            for ( auto i{ start }; i < end; ++i )
            {
                sum.fetch_add( 1, std::memory_order_relaxed );
            }
        }
    ) );
    runner.drain();
    EXPECT_EQ( sum.load(), 1000u );
}

TEST( SweaterLibuv, SpreadTheSweat_NoLoop_FallsBackSerial )
{
    psi::sweater::libuv::shop shop;

    std::atomic<std::uint32_t> sum{ 0 };
    EXPECT_TRUE( shop.spread_the_sweat(
        256,
        [&]( auto const start, auto const end ) noexcept
        {
            for ( auto i{ start }; i < end; ++i )
            {
                sum.fetch_add( 1, std::memory_order_relaxed );
            }
        }
    ) );
    EXPECT_EQ( sum.load(), 256u );
}

TEST( SweaterLibuv, FireWithAfter_RunsWorkAndAfter )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );

    bound_shop bound{ runner };
    auto & shop{ bound.shop };

    std::atomic<bool> work_done{ false };
    std::atomic<bool> after_done{ false };

    EXPECT_TRUE( shop.fire_with_after(
        [&]() noexcept { work_done.store( true, std::memory_order_release ); },
        [&]() noexcept { after_done.store( true, std::memory_order_release ); }
    ) );

    auto const deadline{ std::chrono::steady_clock::now() + std::chrono::seconds{ 5 } };
    while ( !after_done.load( std::memory_order_acquire ) && std::chrono::steady_clock::now() < deadline )
    {
        (void)uv_run( runner.get(), UV_RUN_ONCE );
    }

    EXPECT_TRUE( work_done.load( std::memory_order_acquire ) );
    EXPECT_TRUE( after_done.load( std::memory_order_acquire ) );
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

TEST( SweaterLibuv, FireAndForget_RunsWork )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );

    bound_shop bound{ runner };
    auto & shop{ bound.shop };

    std::atomic<bool> done{ false };
    EXPECT_TRUE( shop.fire_and_forget( [&]() noexcept { done.store( true, std::memory_order_release ); } ) );

    auto const deadline{ std::chrono::steady_clock::now() + std::chrono::seconds{ 5 } };
    while ( !done.load( std::memory_order_acquire ) && std::chrono::steady_clock::now() < deadline )
    {
        (void)uv_run( runner.get(), UV_RUN_ONCE );
    }

    EXPECT_TRUE( done.load( std::memory_order_acquire ) );
    runner.drain();
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

// Regression: a spread issued FROM a pool worker must not deadlock even when
// every pool slot is occupied by such a spreading task. Saturate the pool with
// number_of_workers() fire_and_forget tasks that each spread — with the old
// queue-and-wait implementation every worker blocked on chunks that had no
// free slot to run on; the steal-back pass makes each caller reclaim and run
// its own chunks inline.
TEST( SweaterLibuv, SpreadTheSweat_FromSaturatedPoolWorkers_NoDeadlock )
{
    loop_guard runner;
    ASSERT_TRUE( runner.ok );

    bound_shop bound{ runner };
    auto & shop{ bound.shop };

    auto const spreaders{ static_cast<std::uint32_t>( shop.number_of_workers() ) };
    constexpr std::uint32_t iterations_per_spread{ 1000 };

    std::atomic<std::uint32_t> sum      { 0 };
    std::atomic<std::uint32_t> completed{ 0 };

    for ( std::uint32_t s{ 0 }; s < spreaders; ++s )
    {
        ASSERT_TRUE( shop.fire_and_forget(
            [&]() noexcept
            {
                (void)shop.spread_the_sweat(
                    iterations_per_spread,
                    [&]( auto const start, auto const end ) noexcept
                    {
                        for ( auto i{ start }; i < end; ++i )
                        {
                            sum.fetch_add( 1, std::memory_order_relaxed );
                        }
                    }
                );
                completed.fetch_add( 1, std::memory_order_acq_rel );
            }
        ) );
    }

    auto const deadline{ std::chrono::steady_clock::now() + std::chrono::seconds{ 30 } };
    while ( completed.load( std::memory_order_acquire ) != spreaders && std::chrono::steady_clock::now() < deadline )
    {
        (void)uv_run( runner.get(), UV_RUN_ONCE );
    }

    ASSERT_EQ( completed.load( std::memory_order_acquire ), spreaders ) << "deadlocked: spreads from saturated pool workers never finished";
    EXPECT_EQ( sum.load(), spreaders * iterations_per_spread );
    runner.drain();
    EXPECT_EQ( psi::sweater::detail::in_flight_count(), 0u );
}

TEST( SweaterLibuv, NumberOfWorkers_MatchesLibuvPoolSizing )
{
    auto const reported{ psi::sweater::libuv::shop::number_of_workers() };
    // Mirrors uv/threadpool.c: default 4 unless UV_THREADPOOL_SIZE overrides, at least 1.
    if ( auto const * const env{ std::getenv( "UV_THREADPOOL_SIZE" ) }; env && std::atoi( env ) >= 0 )
    {
        // Same clamp as the implementation: hardware_concurrency_t's range
        // (no separate hardcoded cap — keeps the test in lockstep should the
        // type ever widen).
        auto const expected{ std::clamp( std::atoi( env ), 1,
            static_cast<int>( std::numeric_limits<psi::sweater::libuv::hardware_concurrency_t>::max() ) ) };
        EXPECT_EQ( static_cast<int>( reported ), expected );
    }
    else
    {
        EXPECT_EQ( reported, 4 );
    }
}
