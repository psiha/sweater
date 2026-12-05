//==============================================================================
// The coroutine side that every shop has: submit_raw(), the one primitive that
// the shared awaiters (coroutine_awaiters.hpp) are built on, and
// co_await shop.schedule(). The test runs on the shop that the build selects
// (the generic pool, Grand Central Dispatch, the Windows thread pool...) and
// on the single-threaded shop.
//==============================================================================

#include <psi/sweater/sweater.hpp>
#include <psi/sweater/impls/single_threaded.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <coroutine>
#include <cstdint>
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
