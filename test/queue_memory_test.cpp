//==============================================================================
// The moodycamel queue gets its memory from operator new, so from the allocator
// of the program, and an enqueue that gets no memory reports it.
// The sanitizers have an operator new of their own, so a build with one does not
// count the blocks or refuse them. It still fills and empties a queue, so the
// sanitizer checks how the blocks are allocated and released.
//
// Copyright (c) Domagoj Saric.
// SPDX-License-Identifier: MIT
//==============================================================================

#include <psi/sweater/queues/mpmc_moodycamel.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>

#if defined( __SANITIZE_THREAD__ ) || defined( __SANITIZE_ADDRESS__ )
#   define SWEATER_TEST_REPLACES_NEW 0
#elif defined( __has_feature )
#   if __has_feature( thread_sanitizer ) || __has_feature( address_sanitizer )
#       define SWEATER_TEST_REPLACES_NEW 0
#   endif
#endif
#ifndef SWEATER_TEST_REPLACES_NEW
#   define SWEATER_TEST_REPLACES_NEW 1
#endif

namespace
{
    // one thread only
    std::uint64_t allocations  { 0 };
    std::uint64_t deallocations{ 0 };
    [[ maybe_unused ]] bool refuse{ false }; // only the replaced operator new reads it
} // anonymous namespace

#if SWEATER_TEST_REPLACES_NEW
// GCC pairs a replaced operator delete that calls free() with the operator new
// that it does not see is replaced too.
#if defined( __GNUC__ ) && !defined( __clang__ )
#   pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
void * operator new( std::size_t const size )
{
    ++allocations;
    if ( auto const p{ std::malloc( size ? size : 1 ) } )
        return p;
    throw std::bad_alloc{};
}
void * operator new( std::size_t const size, std::nothrow_t const & ) noexcept
{
    if ( refuse )
        return nullptr;
    ++allocations;
    return std::malloc( size ? size : 1 );
}
void operator delete( void * const p              ) noexcept { deallocations += ( p != nullptr ); std::free( p ); }
void operator delete( void * const p, std::size_t ) noexcept { deallocations += ( p != nullptr ); std::free( p ); }
#endif // SWEATER_TEST_REPLACES_NEW

//------------------------------------------------------------------------------
namespace psi::sweater::queues
{
//------------------------------------------------------------------------------

namespace
{
    // The queue takes blocks as it is filled and gives them back when it is
    // destroyed.
    void fill_and_empty_a_queue()
    {
        mpmc_moodycamel<int> queue;
        for ( int i{ 0 }; i < 1000; ++i )
            ASSERT_TRUE( queue.enqueue( i ) );
        for ( int i{ 0 }; i < 1000; ++i )
        {
            int item{ -1 };
            ASSERT_TRUE( queue.dequeue( item ) );
            EXPECT_EQ( item, i );
        }
    }
} // anonymous namespace

TEST( QueueMemory, FilledAndEmptied ) { fill_and_empty_a_queue(); }

TEST( QueueMemory, ComesFromOperatorNew )
{
    if ( !SWEATER_TEST_REPLACES_NEW )
        GTEST_SKIP() << "allocations are not counted under a sanitizer";
    auto const allocations_before  { allocations   };
    auto const deallocations_before{ deallocations };
    fill_and_empty_a_queue();
    EXPECT_GT( allocations, allocations_before );
    EXPECT_EQ( allocations - allocations_before, deallocations - deallocations_before );
}

TEST( QueueMemory, AnEnqueueWithoutMemoryFails )
{
    if ( !SWEATER_TEST_REPLACES_NEW )
        GTEST_SKIP() << "allocations are not refused under a sanitizer";
    mpmc_moodycamel<int> queue;
    refuse = true;
    int accepted{ 0 };
    while ( ( accepted < 100'000 ) && queue.enqueue( accepted ) )
        ++accepted;
    refuse = false;
    EXPECT_LT( accepted, 100'000 );
    EXPECT_TRUE( queue.enqueue( accepted ) );
    for ( int i{ 0 }; i <= accepted; ++i )
    {
        int item{ -1 };
        ASSERT_TRUE( queue.dequeue( item ) );
        EXPECT_EQ( item, i );
    }
}

//------------------------------------------------------------------------------
} // namespace psi::sweater::queues
//------------------------------------------------------------------------------
