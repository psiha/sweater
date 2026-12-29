//==============================================================================
// Tests of the token count of psi::thrd_lite::semaphore (semaphore.hpp). A
// generic pool signals a worker once for every item queued on it, and the tokens
// pile up while the worker runs something else, so the count has to hold far
// more tokens than there are threads.
//==============================================================================

#include <psi/sweater/threading/semaphore.hpp>

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

namespace
{
    // More than a 16 bit count holds (and so more than an 8 bit one).
    constexpr std::uint32_t many_tokens{ 70'000 };
} // anonymous namespace

TEST( Semaphore, HandsOutEveryTokenItWasSignalled )
{
    semaphore tokens;
    for ( std::uint32_t i{ 0 }; i < many_tokens; ++i )
        tokens.signal();
    EXPECT_EQ( tokens.pending(), static_cast<std::int32_t>( many_tokens ) );

    std::uint32_t taken{ 0 };
    while ( ( taken < many_tokens ) && tokens.try_wait() )
        ++taken;
    EXPECT_EQ( taken, many_tokens );
    EXPECT_FALSE( tokens.try_wait() );
    EXPECT_EQ( tokens.pending(), 0 );
}

namespace
{
    // Threads that wait on one semaphore. On the heap, with the threads detached: a
    // waiter that is never woken must neither hang the test nor outlive its semaphore.
    struct sleepers
    {
        semaphore        tokens;
        std::atomic<int> woken{ 0 };

        // Returns once every waiter is in debt, with time for the last ones to fall asleep.
        void start( int const count )
        {
            for ( int i{ 0 }; i < count; ++i )
            {
                std::thread{ [ this ]
                {
                    tokens.wait();
                    ++woken;
                } }.detach();
            }
            ASSERT_TRUE( sweater::test::wait_for( [ & ] { return tokens.pending() == -count; } ) );
            std::this_thread::sleep_for( std::chrono::milliseconds{ 200 } );
        }

        bool wakes( int const count )
        {
            return sweater::test::wait_for( [ & ] { return woken == count; }, std::chrono::seconds{ 10 } );
        }
    }; // struct sleepers
} // anonymous namespace

TEST( Semaphore, ASignalWakesAsManyAsItsCount )
{
    auto * const p_state{ new sleepers };
    p_state->start( 4 );
    p_state->tokens.signal( 3 );
    ASSERT_TRUE( p_state->wakes( 3 ) ) << p_state->woken << " of 3 woke";
    std::this_thread::sleep_for( std::chrono::milliseconds{ 50 } );
    EXPECT_EQ( p_state->woken, 3 );
    p_state->tokens.signal();
    ASSERT_TRUE( p_state->wakes( 4 ) );
    delete p_state;
}

TEST( Semaphore, ATokenTakenWithoutSleepingIsNotHandedOutAgain )
{
    auto * const p_state{ new sleepers };
    p_state->tokens.signal(); // nobody waits yet
    p_state->tokens.wait();
    p_state->start( 1 );
    EXPECT_EQ( p_state->woken, 0 );
    p_state->tokens.signal();
    ASSERT_TRUE( p_state->wakes( 1 ) );
    delete p_state;
}

// More sleepers than a worker index of 8 bits counts (the type of the count that
// signal() takes, see hardware_concurrency.hpp).
TEST( Semaphore, WakesOneOf256Sleepers )
{
    auto * const p_state{ new sleepers };
    p_state->start( 256 );
    for ( int woken{ 1 }; woken <= 3; ++woken )
    {
        p_state->tokens.signal();
        ASSERT_TRUE( p_state->wakes( woken ) ) << "signal " << woken;
    }
    p_state->tokens.signal( 253 );
    ASSERT_TRUE( p_state->wakes( 256 ) ) << p_state->woken << " of 256 woke";
    delete p_state;
}

TEST( Semaphore, WakesASleeperAfterManyTokens )
{
    // On the heap, with the waiting thread detached if it gets stuck: a waiter
    // that is never woken must neither hang the test nor outlive its
    // semaphore.
    struct state
    {
        semaphore         tokens;
        std::atomic<bool> drained{ false };
        std::atomic<bool> woken  { false };
    };
    auto * const p_state{ new state };
    for ( std::uint32_t i{ 0 }; i < many_tokens; ++i )
        p_state->tokens.signal();

    std::thread waiter
    {
        [ p_state ]
        {
            for ( std::uint32_t i{ 0 }; i < many_tokens; ++i )
                p_state->tokens.wait(); // each returns at once: there is a token for it
            p_state->drained.store( true );
            p_state->tokens.wait(); // sleeps: no token left for it
            p_state->woken.store( true );
        }
    };
    auto const wait_for{ [ & ]( std::atomic<bool> const & flag )
    {
        return sweater::test::wait_for( [ & ] { return flag.load(); }, std::chrono::seconds{ 10 }, std::chrono::milliseconds{ 1 } );
    } };
    auto const give_up{ [ & ]( char const * const what )
    {
        waiter.detach(); // and the state leaks with it
        return what;
    } };

    if ( !wait_for( p_state->drained ) )
        FAIL() << give_up( "a wait for a signalled token blocked" );
    std::this_thread::sleep_for( std::chrono::milliseconds{ 50 } );
    EXPECT_FALSE( p_state->woken.load() );
    p_state->tokens.signal();
    if ( !wait_for( p_state->woken ) )
        FAIL() << give_up( "the sleeper was not woken" );
    waiter.join();
    delete p_state;
}

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
