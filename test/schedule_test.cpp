//==============================================================================
// The coroutine side that every shop has: submit_raw(), the one primitive that
// the shared awaiters (coroutine_awaiters.hpp) are built on,
// co_await shop.schedule() and co_await shop.spread_async(). The test runs on the shop that the build selects
// (the generic pool, Grand Central Dispatch, the Windows thread pool...) and
// on the single-threaded shop.
//==============================================================================

#include <psi/sweater/sweater.hpp>
#include <psi/sweater/impls/single_threaded.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <coroutine>
#include <cstdint>
#include <deque>
#include <exception>
#include <thread>
#include <type_traits>
#include <vector>

static_assert( psi::sweater::raw_submitter<psi::sweater::shop> );
static_assert( psi::sweater::raw_submitter<psi::sweater::single_threaded::shop> );

namespace
{
    // A coroutine that starts at once and that nobody awaits: the test waits
    // on a counter that the coroutine decrements at its end.
    struct detached
    {
        struct promise_type
        {
            detached            get_return_object  () const noexcept { return {}; }
            std::suspend_never  initial_suspend    () const noexcept { return {}; }
            std::suspend_never  final_suspend      () const noexcept { return {}; }
            void                return_void        () const noexcept {}
            [[ noreturn ]] void unhandled_exception() const noexcept { std::terminate(); }
        };
    };

    void wait_for_zero( std::atomic<std::uint32_t> & remaining ) noexcept
    {
        for ( auto left{ remaining.load( std::memory_order_acquire ) }; left != 0; left = remaining.load( std::memory_order_acquire ) )
            remaining.wait( left, std::memory_order_acquire );
    }

    void finish( std::atomic<std::uint32_t> & remaining ) noexcept
    {
        if ( remaining.fetch_sub( 1, std::memory_order_acq_rel ) == 1 )
            remaining.notify_all();
    }

    struct raw_call
    {
        std::atomic<std::uint32_t> calls{ 1 };
        std::atomic<std::uint32_t> total{ 0 };
    };
    void count_the_call( void * const context ) noexcept
    {
        auto & call{ *static_cast<raw_call *>( context ) };
        call.total.fetch_add( 1, std::memory_order_relaxed );
        finish( call.calls );
    }

    struct hops_result
    {
        std::thread::id before;
        std::thread::id after ;
    };

    template <typename Shop>
    detached hop( Shop & shop, std::uint32_t const hops, hops_result & result, std::atomic<std::uint32_t> & remaining )
    {
        result.before = std::this_thread::get_id();
        for ( std::uint32_t i{ 0 }; i < hops; ++i )
            co_await shop.schedule();
        result.after = std::this_thread::get_id();
        finish( remaining );
    }

    // A coroutine that hops from inside the pool, as the ones of a many-stage
    // pipeline do, and the ones that it starts hop too.
    template <typename Shop>
    detached hop_from_a_worker( Shop & shop, std::uint32_t const hops, std::atomic<std::uint32_t> & hopped, std::atomic<std::uint32_t> & remaining )
    {
        co_await shop.schedule();
        for ( std::uint32_t i{ 0 }; i < hops; ++i )
        {
            co_await shop.schedule();
            hopped.fetch_add( 1, std::memory_order_relaxed );
        }
        finish( remaining );
    }

    struct spread_run
    {
        explicit spread_run( std::uint32_t const iterations ) : hits( iterations ) {}

        std::vector<std::atomic<std::uint32_t>> hits;
        std::atomic<std::uint32_t>              resumed{ 0 };
        std::uint32_t                           seen_at_resume{ 0 }; // iterations done when the coroutine went on
    };

    template <typename Shop>
    detached await_spread( Shop & shop, spread_run & run, std::uint32_t const parallelizable_iterations_count, std::atomic<std::uint32_t> & remaining )
    {
        co_await shop.spread_async
        (
            static_cast<std::uint32_t>( run.hits.size() ),
            [ &run ]( std::uint32_t const begin, std::uint32_t const end ) noexcept
            {
                for ( auto i{ begin }; i < end; ++i )
                    run.hits[ i ].fetch_add( 1, std::memory_order_relaxed );
            },
            parallelizable_iterations_count
        );
        for ( auto const & hit : run.hits )
            run.seen_at_resume += hit.load( std::memory_order_relaxed );
        run.resumed.fetch_add( 1, std::memory_order_relaxed );
        finish( remaining );
    }

    void expect_one_run( spread_run const & run )
    {
        EXPECT_EQ( run.resumed.load(), 1u );
        EXPECT_EQ( run.seen_at_resume, run.hits.size() );
        for ( auto const & hit : run.hits )
            ASSERT_EQ( hit.load(), 1u );
    }

    // The awaiting thread's piece waits until another thread has one, and that
    // one waits until the awaiting thread is out of the coroutine: this ends
    // only if the awaiting thread does not wait for the spread.
    struct held_spread
    {
        std::thread::id            awaiting_thread{ std::this_thread::get_id() };
        std::atomic<bool>          helper_inside{ false };
        std::atomic<bool>          caller_left  { false };
        std::atomic<std::uint32_t> remaining    { 1 };
    };

    template <typename Shop>
    detached await_held_spread( Shop & shop, held_spread & held )
    {
        co_await shop.spread_async( 2, [ &held ]( std::uint32_t, std::uint32_t ) noexcept
        {
            if ( std::this_thread::get_id() == held.awaiting_thread )
            {
                held.helper_inside.wait( false );
            }
            else
            {
                held.helper_inside.store( true );
                held.helper_inside.notify_all();
                held.caller_left.wait( false );
            }
        } );
        finish( held.remaining );
    }

    // A shop that takes a given number of calls, runs each on a thread of its
    // own and refuses the rest.
    class limited_shop : public psi::sweater::with_counted_awaitables<limited_shop>
    {
    public:
        explicit limited_shop( std::uint32_t const accepts ) noexcept : accepts_{ accepts } {}
        ~limited_shop() { for ( auto & call : calls_ ) call.join(); }

        static std::uint32_t number_of_workers() noexcept { return 4; }

        template <void ( * fn )( void * ) noexcept>
        bool submit_raw( void * const context ) noexcept
        {
            if ( calls_.size() == accepts_ )
                return false;
            calls_.emplace_back( fn, context );
            return true;
        }

        std::size_t taken() const noexcept { return calls_.size(); }

    private:
        std::vector<std::thread> calls_;
        std::uint32_t            accepts_;
    }; // class limited_shop

    template <typename Shop>
    class ShopCoroutines : public testing::Test {};

    using shops = testing::Types<psi::sweater::shop, psi::sweater::single_threaded::shop>;
    TYPED_TEST_SUITE( ShopCoroutines, shops );
} // anonymous namespace

TYPED_TEST( ShopCoroutines, SubmitRawRunsTheCallOnceWhenItIsQueued )
{
    TypeParam shop;
    raw_call call;
    auto const queued{ shop.template submit_raw<&count_the_call>( &call ) };
    if ( queued )
    {
        wait_for_zero( call.calls );
        EXPECT_EQ( call.total.load(), 1u );
    }
    else
    {
        EXPECT_EQ( call.total.load(), 0u ) << "a call that was not queued must not run";
    }
    if constexpr ( std::is_same_v<TypeParam, psi::sweater::single_threaded::shop> )
    {
        EXPECT_FALSE( queued ) << "a shop without workers queues nothing";
    }
}

TYPED_TEST( ShopCoroutines, ScheduleResumesTheCoroutineOnce )
{
    TypeParam shop;
    hops_result result;
    std::atomic<std::uint32_t> remaining{ 1 };
    hop( shop, 1, result, remaining );
    wait_for_zero( remaining );
    EXPECT_NE( result.after, std::thread::id{} );
    if constexpr ( std::is_same_v<TypeParam, psi::sweater::single_threaded::shop> )
    {
        EXPECT_EQ( result.after, result.before ) << "without workers the coroutine goes on where it is";
    }
}

TYPED_TEST( ShopCoroutines, ScheduleLeavesTheThreadOfTheCallerWhenThereAreWorkers )
{
    TypeParam shop;
    raw_call probe;
    if ( !shop.template submit_raw<&count_the_call>( &probe ) )
        GTEST_SKIP() << "this shop has no workers to move a coroutine to";
    wait_for_zero( probe.calls );

    hops_result result;
    std::atomic<std::uint32_t> remaining{ 1 };
    hop( shop, 1, result, remaining );
    wait_for_zero( remaining );
    EXPECT_NE( result.after, result.before );
}

TYPED_TEST( ShopCoroutines, ManyHopsFromManyCoroutinesEachFinishOnce )
{
    TypeParam shop;
    constexpr std::uint32_t coroutines{ 64 };
    constexpr std::uint32_t hops      { 50 };
    std::atomic<std::uint32_t> remaining{ coroutines };
    std::atomic<std::uint32_t> hopped   { 0 };
    for ( std::uint32_t i{ 0 }; i < coroutines; ++i )
        hop_from_a_worker( shop, hops, hopped, remaining );
    wait_for_zero( remaining );
    EXPECT_EQ( hopped.load(), coroutines * hops );
}

TYPED_TEST( ShopCoroutines, SpreadAsyncRunsEveryIterationOnceAndResumesOnce )
{
    TypeParam shop;
    for ( std::uint32_t const iterations : { 0U, 1U, 2U, 3U, 7U, 64U, 1'000U, 100'003U } )
    {
        for ( std::uint32_t const parallelizable : { 1U, 8U, 1'000'000U } )
        {
            for ( int repeat{ 0 }; repeat < 20; ++repeat )
            {
                spread_run run{ iterations };
                std::atomic<std::uint32_t> remaining{ 1 };
                await_spread( shop, run, parallelizable, remaining );
                wait_for_zero( remaining );
                expect_one_run( run );
            }
        }
    }
}

// The share of a refused call goes to the calls that were taken and to the
// awaiting thread; with none taken the coroutine does not suspend.
TEST( CountedSpread, RunsEveryIterationOnceWhenCallsAreRefused )
{
    for ( std::uint32_t accepts{ 0 }; accepts < limited_shop::number_of_workers(); ++accepts )
    {
        for ( int repeat{ 0 }; repeat < 50; ++repeat )
        {
            spread_run run{ 1'000U };
            std::atomic<std::uint32_t> remaining{ 1 };
            limited_shop shop{ accepts }; // last: joins its threads before the rest goes
            await_spread( shop, run, 1, remaining );
            if ( accepts == 0 )
            {
                ASSERT_EQ( remaining.load(), 0u );
            }
            wait_for_zero( remaining );
            expect_one_run( run );
            ASSERT_EQ( shop.taken(), accepts );
        }
    }
}

TYPED_TEST( ShopCoroutines, SpreadAsyncFromMoreCoroutinesThanWorkers )
{
    TypeParam shop;
    auto const coroutines{ 8U * static_cast<std::uint32_t>( shop.number_of_workers() ) };
    std::deque<spread_run> runs;
    std::atomic<std::uint32_t> remaining{ coroutines };
    for ( std::uint32_t i{ 0 }; i < coroutines; ++i )
        await_spread( shop, runs.emplace_back( 257U ), 1, remaining );
    wait_for_zero( remaining );
    for ( auto const & run : runs )
        expect_one_run( run );
}

TYPED_TEST( ShopCoroutines, SpreadAsyncFromInsideABlockingSpread )
{
    TypeParam shop;
    constexpr std::uint32_t coroutines{ 64 };
    std::deque<spread_run> runs;
    for ( std::uint32_t i{ 0 }; i < coroutines; ++i )
        runs.emplace_back( 129U );
    std::atomic<std::uint32_t> remaining{ coroutines };
    shop.spread_the_sweat( coroutines, [ & ]( std::uint32_t const begin, std::uint32_t const end ) noexcept
    {
        for ( auto i{ begin }; i < end; ++i )
            await_spread( shop, runs[ i ], 1, remaining );
    } );
    wait_for_zero( remaining );
    for ( auto const & run : runs )
        expect_one_run( run );
}

TYPED_TEST( ShopCoroutines, SpreadAsyncDoesNotHoldTheAwaitingThread )
{
    TypeParam shop;
    if ( shop.number_of_workers() < 2 )
        GTEST_SKIP() << "needs a second thread";
    held_spread held;
    await_held_spread( shop, held );
    EXPECT_EQ( held.remaining.load(), 1u ) << "the other thread is still inside its piece";
    held.caller_left.store( true );
    held.caller_left.notify_all();
    wait_for_zero( held.remaining );
}
