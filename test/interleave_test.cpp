//==============================================================================
// interleave(): every index runs once, the results match the plain loop, at
// most G bodies are in flight, and frames that fit their slots are not
// allocated.
//==============================================================================

#include <psi/sweater/interleave.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <numeric>
#include <vector>

#if defined( __SANITIZE_THREAD__ ) || defined( __SANITIZE_ADDRESS__ )
#   define SWEATER_TEST_COUNTS_ALLOCATIONS 0
#elif defined( __has_feature )
#   if __has_feature( thread_sanitizer ) || __has_feature( address_sanitizer )
#       define SWEATER_TEST_COUNTS_ALLOCATIONS 0
#   endif
#endif
#ifndef SWEATER_TEST_COUNTS_ALLOCATIONS
#   define SWEATER_TEST_COUNTS_ALLOCATIONS 1
#endif

namespace
{
    std::uint64_t allocations{ 0 }; // one thread only
} // anonymous namespace

#if SWEATER_TEST_COUNTS_ALLOCATIONS
void * operator new( std::size_t const size )
{
    ++allocations;
    if ( auto const p{ std::malloc( size ? size : 1 ) } )
        return p;
    throw std::bad_alloc{};
}
void * operator new( std::size_t const size, std::nothrow_t const & ) noexcept
{
    ++allocations;
    return std::malloc( size ? size : 1 );
}
void operator delete( void * const p                         ) noexcept { std::free( p ); }
void operator delete( void * const p, std::size_t            ) noexcept { std::free( p ); }
void operator delete( void * const p, std::nothrow_t const & ) noexcept { std::free( p ); }
#endif // SWEATER_TEST_COUNTS_ALLOCATIONS

//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

namespace
{
    std::vector<std::uint32_t> sorted_values( std::size_t const size )
    {
        std::vector<std::uint32_t> values( size );
        for ( std::size_t i{ 0 }; i < size; ++i )
            values[ i ] = static_cast<std::uint32_t>( 3 * i + 1 );
        return values;
    }

    // Branch free lower bound, one co_await per step: the lookups take the
    // same number of steps.
    template <std::uint32_t G>
    std::vector<std::size_t> interleaved_lower_bounds( std::vector<std::uint32_t> const & values, std::vector<std::uint32_t> const & keys, bool const enabled = true )
    {
        std::vector<std::size_t> found( keys.size(), ~std::size_t{ 0 } );
        interleave<G>( keys.size(), [ & ]( interleaver & il, std::size_t const i ) -> interleave_task
        {
            auto const * first { values.data() };
            auto         length{ values.size() };
            while ( length > 1 )
            {
                auto const half{ length / 2 };
                co_await il.prefetch( &first[ half - 1 ] );
                first   = ( first[ half - 1 ] < keys[ i ] ) ? first + half : first;
                length -= half;
            }
            found[ i ] = static_cast<std::size_t>( first - values.data() ) + ( ( length == 1 ) && ( *first < keys[ i ] ) );
        }, enabled );
        return found;
    }

    std::vector<std::size_t> plain_lower_bounds( std::vector<std::uint32_t> const & values, std::vector<std::uint32_t> const & keys )
    {
        std::vector<std::size_t> found( keys.size() );
        for ( std::size_t i{ 0 }; i < keys.size(); ++i )
            found[ i ] = static_cast<std::size_t>( std::ranges::lower_bound( values, keys[ i ] ) - values.begin() );
        return found;
    }

    std::vector<std::uint32_t> some_keys( std::size_t const count, std::uint32_t const range )
    {
        std::vector<std::uint32_t> keys( count );
        std::uint64_t state{ 0x9E3779B97F4A7C15ULL };
        for ( auto & key : keys )
        {
            state = state * 6364136223846793005ULL + 1442695040888963407ULL;
            key   = static_cast<std::uint32_t>( ( state >> 33 ) % ( range + 2 ) );
        }
        return keys;
    }
} // anonymous namespace

TEST( Interleave, FindsWhatThePlainLoopFinds )
{
    for ( std::size_t const size : { std::size_t{ 1 }, std::size_t{ 2 }, std::size_t{ 7 }, std::size_t{ 1'000 }, std::size_t{ 100'003 } } )
    {
        auto const values{ sorted_values( size ) };
        auto const keys  { some_keys( 5'000, static_cast<std::uint32_t>( 3 * size + 2 ) ) };
        auto const expected{ plain_lower_bounds( values, keys ) };
        EXPECT_EQ( interleaved_lower_bounds< 1>( values, keys        ), expected ) << size;
        EXPECT_EQ( interleaved_lower_bounds< 3>( values, keys        ), expected ) << size;
        EXPECT_EQ( interleaved_lower_bounds<16>( values, keys        ), expected ) << size;
        EXPECT_EQ( interleaved_lower_bounds<16>( values, keys, false ), expected ) << size;
    }
}

TEST( Interleave, NoIndexIsNothingToDo )
{
    int runs{ 0 };
    interleave<8>( 0, [ & ]( interleaver &, std::size_t ) -> interleave_task { ++runs; co_return; } );
    EXPECT_EQ( runs, 0 );
}

// Lookups of different lengths: the bodies finish out of order, the next
// index starts in the place of each, and never more than G are in flight.
TEST( Interleave, BodiesOfDifferentLengthsKeepAtMostGInFlight )
{
    constexpr std::uint32_t G{ 8 };
    std::size_t const count{ 1'000 };
    std::vector<int> runs( count, 0 );
    int in_flight{ 0 }, most_in_flight{ 0 };
    interleave<G>( count, [ & ]( interleaver & il, std::size_t const i ) -> interleave_task
    {
        most_in_flight = std::max( most_in_flight, ++in_flight );
        for ( std::size_t step{ 0 }; step < i % 13; ++step )
            co_await il.yield();
        ++runs[ i ];
        --in_flight;
    } );
    EXPECT_EQ( most_in_flight, int{ G } );
    EXPECT_TRUE( std::ranges::all_of( runs, []( int const r ) { return r == 1; } ) );
}

// With enabled = false the bodies run one after another.
TEST( Interleave, DisabledRunsTheBodiesInOrder )
{
    std::vector<std::size_t> order;
    interleave<8>( 100, [ & ]( interleaver & il, std::size_t const i ) -> interleave_task
    {
        co_await il.yield();
        co_await il.yield();
        order.push_back( i );
    }, false );
    std::vector<std::size_t> expected( 100 );
    std::iota( expected.begin(), expected.end(), std::size_t{ 0 } );
    EXPECT_EQ( order, expected );
}

TEST( Interleave, FramesThatFitTheirSlotsAreNotAllocated )
{
    if ( !SWEATER_TEST_COUNTS_ALLOCATIONS )
        GTEST_SKIP() << "allocations are not counted under a sanitizer";
    auto const values{ sorted_values( 100'000 ) };
    auto const keys  { some_keys( 10'000, 300'002 ) };
    std::vector<std::size_t> found( keys.size() );
    auto const before{ allocations };
    interleave<16>( keys.size(), [ & ]( interleaver & il, std::size_t const i ) -> interleave_task
    {
        auto const * first { values.data() };
        auto         length{ values.size() };
        while ( length > 1 )
        {
            auto const half{ length / 2 };
            co_await il.prefetch( &first[ half - 1 ] );
            first   = ( first[ half - 1 ] < keys[ i ] ) ? first + half : first;
            length -= half;
        }
        found[ i ] = static_cast<std::size_t>( first - values.data() );
    } );
    EXPECT_EQ( allocations - before, 0U );
}

// A frame larger than its slot comes from the heap, and goes back to it.
TEST( Interleave, FramesLargerThanTheirSlotsComeFromTheHeap )
{
    std::uint64_t sum{ 0 };
    interleave<4, 64>( 100, [ & ]( interleaver & il, std::size_t const i ) -> interleave_task
    {
        volatile std::uint64_t big[ 64 ]; // kept across the switch: the frame outgrows 64 bytes
        for ( auto & b : big )
            b = i;
        co_await il.yield();
        for ( auto const & b : big )
            sum += b;
    } );
    EXPECT_EQ( sum, std::uint64_t{ 64 } * ( 99 * 100 / 2 ) );
}

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
