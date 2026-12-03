//==============================================================================
// Tests of the token count of psi::thrd_lite::semaphore (semaphore.hpp). A
// generic pool signals a worker once for every item queued on it, and the tokens
// pile up while the worker runs something else, so the count has to hold far
// more tokens than there are threads.
//==============================================================================

#include <psi/sweater/threading/semaphore.hpp>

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
        auto const deadline{ std::chrono::steady_clock::now() + std::chrono::seconds{ 10 } };
        while ( !flag.load() && ( std::chrono::steady_clock::now() < deadline ) )
            std::this_thread::sleep_for( std::chrono::milliseconds{ 1 } );
        return flag.load();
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
