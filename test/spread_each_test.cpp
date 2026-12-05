//==============================================================================
// spread_each: one index at a time, every index once, a throw comes out of
// the call after every index has run, every part runs in the caller's part
// scope, and calls nest.
//
// The tests run on the shop the build selects and on the single-threaded one.
//==============================================================================

#include <psi/sweater/spread_each.hpp>
#include <psi/sweater/sweater.hpp>
#include <psi/sweater/impls/single_threaded.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

//------------------------------------------------------------------------------
namespace
{
//------------------------------------------------------------------------------

using psi::sweater::iterations_t;
using psi::sweater::spread_each;

class item_error : public std::runtime_error
{
public:
    explicit item_error( iterations_t const failed_index )
        : std::runtime_error{ "item " + std::to_string( failed_index ) }, index{ failed_index } {}

    iterations_t index;
};

template <typename Shop>
class SpreadEach : public ::testing::Test
{
protected:
    Shop shop;

    // How many parts a loop of many items runs in.
    iterations_t parts() const { return static_cast<iterations_t>( shop.number_of_workers() ); }
};

using shops = ::testing::Types<psi::sweater::shop, psi::sweater::single_threaded::shop>;
TYPED_TEST_SUITE( SpreadEach, shops );

TYPED_TEST( SpreadEach, RunsEveryIndexOnce )
{
    auto const workers{ this->parts() };
    for ( iterations_t const count : { iterations_t{ 0 }, iterations_t{ 1 }, iterations_t{ 2 }, std::max<iterations_t>( workers / 2, 3 ), iterations_t{ 1000 } } )
    {
        auto const calls{ std::make_unique<std::atomic<unsigned>[]>( count + 1 ) };
        std::atomic<iterations_t> started_by_parts{ 0 };
        spread_each
        (
            this->shop, count,
            [ &calls ]( iterations_t const index ) noexcept { calls[ index ].fetch_add( 1, std::memory_order_relaxed ); },
            [ &started_by_parts ]( auto const & run ) noexcept { started_by_parts.fetch_add( run(), std::memory_order_relaxed ); }
        );
        for ( iterations_t index{ 0 }; index < count; ++index )
            EXPECT_EQ( calls[ index ].load(), 1u ) << "count " << count << ", index " << index;
        EXPECT_EQ( started_by_parts.load(), count );
    }
}

TYPED_TEST( SpreadEach, OneItemRunsOnTheCaller )
{
    std::thread::id ran_on;
    spread_each( this->shop, 1, [ &ran_on ]( iterations_t ) noexcept { ran_on = std::this_thread::get_id(); } );
    EXPECT_EQ( ran_on, std::this_thread::get_id() );
}

TYPED_TEST( SpreadEach, IsNoexceptOnlyForWorkThatCannotThrow )
{
    using shop_t = TypeParam;
    auto const nothrow_work{ []( iterations_t ) noexcept {} };
    auto const throwing_work{ []( iterations_t ) {} };
    static_assert(  noexcept( spread_each( std::declval<shop_t &>(), 1, nothrow_work  ) ) );
    static_assert( !noexcept( spread_each( std::declval<shop_t &>(), 1, throwing_work ) ) );
}

// A throw does not stop the loop: every index runs once, and the call ends
// with one of the exceptions. Which one depends on timing.
TYPED_TEST( SpreadEach, AThrowComesOutOfTheCallAndEveryIndexStillRuns )
{
    constexpr iterations_t count{ 1000 };
    auto const calls{ std::make_unique<std::atomic<unsigned>[]>( count ) };
    bool thrown{ false };
    try
    {
        spread_each( this->shop, count, [ & ]( iterations_t const index )
        {
            calls[ index ].fetch_add( 1, std::memory_order_relaxed );
            if ( index % 100 == 10 )
                throw item_error{ index };
        } );
    }
    catch ( item_error const & error )
    {
        thrown = true;
        EXPECT_EQ( error.index % 100, 10u );
    }
    EXPECT_TRUE( thrown );
    for ( iterations_t index{ 0 }; index < count; ++index )
        EXPECT_EQ( calls[ index ].load(), 1u ) << "index " << index;
}

// A throw in a nested loop comes out of its outer item. Every inner item runs,
// and so does every outer item.
TYPED_TEST( SpreadEach, ANestedLoopsThrowComesOutOfItsOuterItem )
{
    constexpr iterations_t outer_count{ 8  };
    constexpr iterations_t inner_count{ 64 };
    constexpr iterations_t failing_outer{ 2 };
    constexpr iterations_t failing_inner{ 5 };
    std::atomic<iterations_t> inner_runs[ outer_count ]{};
    bool thrown{ false };
    try
    {
        spread_each( this->shop, outer_count, [ & ]( iterations_t const outer )
        {
            spread_each( this->shop, inner_count, [ & ]( iterations_t const inner )
            {
                inner_runs[ outer ].fetch_add( 1, std::memory_order_relaxed );
                if ( ( outer == failing_outer ) && ( inner == failing_inner ) )
                    throw item_error{ outer * inner_count + inner };
            } );
        } );
    }
    catch ( item_error const & error )
    {
        thrown = true;
        EXPECT_EQ( error.index, failing_outer * inner_count + failing_inner );
    }
    EXPECT_TRUE( thrown );
    for ( iterations_t outer{ 0 }; outer < outer_count; ++outer )
        EXPECT_EQ( inner_runs[ outer ].load(), inner_count ) << "outer " << outer;
}

// Every item sees the tag its own call's part scope puts in place, also on a
// thread that runs an inner part in the middle of an outer one, and the
// caller's own tag is back in place afterwards.
constinit thread_local unsigned call_tag{ 0 };

struct tag_scope
{
    unsigned tag;

    template <typename Run>
    void operator()( Run const & run ) const noexcept
    {
        auto const outer_tag{ std::exchange( call_tag, tag ) };
        run();
        call_tag = outer_tag;
    }
};

TYPED_TEST( SpreadEach, PartScopeCarriesTheCallersContext )
{
    constexpr unsigned     outer_tag  { 1  };
    constexpr unsigned     caller_tag { 42 };
    constexpr iterations_t outer_count{ 16 };
    constexpr iterations_t inner_count{ 64 };
    std::atomic<unsigned> wrong_tags{ 0 };
    std::atomic<unsigned> inner_items{ 0 };
    call_tag = caller_tag;
    spread_each( this->shop, outer_count, [ & ]( iterations_t const outer ) noexcept
    {
        if ( call_tag != outer_tag )
            wrong_tags.fetch_add( 1, std::memory_order_relaxed );
        auto const inner_tag{ 100 + outer };
        spread_each( this->shop, inner_count, [ & ]( iterations_t ) noexcept
        {
            if ( call_tag != inner_tag )
                wrong_tags.fetch_add( 1, std::memory_order_relaxed );
            inner_items.fetch_add( 1, std::memory_order_relaxed );
            std::this_thread::yield();
        }, tag_scope{ inner_tag } );
        if ( call_tag != outer_tag )
            wrong_tags.fetch_add( 1, std::memory_order_relaxed );
    }, tag_scope{ outer_tag } );
    EXPECT_EQ( wrong_tags.load(), 0u );
    EXPECT_EQ( inner_items.load(), outer_count * inner_count );
    EXPECT_EQ( call_tag, caller_tag );
}

//------------------------------------------------------------------------------
} // anonymous namespace
//------------------------------------------------------------------------------
