//==============================================================================
// psi::thrd_lite::monitor (monitor.hpp): predicate waits, timed waits,
// notification and many waiters.
//==============================================================================

#include <psi/sweater/threading/monitor.hpp>

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

using namespace std::chrono_literals;
using steady = std::chrono::steady_clock;

// Slack for timers that may fire a scheduler tick early (Windows).
constexpr auto timer_slack{ 20ms };

TEST( Monitor, WaitReturnsAtOnceWhenTheConditionHolds )
{
    monitor m;
    monitor::lock_t lock{ m };
    int calls{ 0 };
    m.wait( lock, [ & ] { ++calls; return true; } );
    EXPECT_EQ( calls, 1 );
    EXPECT_TRUE( lock.owns_lock() );
}

TEST( Monitor, WaitIsReleasedByChange )
{
    monitor m;
    bool ready{ false };
    std::thread setter{ [ & ] { std::this_thread::sleep_for( 20ms ); m.change( [ & ] { ready = true; } ); } };
    {
        monitor::lock_t lock{ m };
        m.wait( lock, [ & ] { return ready; } );
        EXPECT_TRUE( ready );
        EXPECT_TRUE( lock.owns_lock() );
    }
    setter.join();
}

TEST( Monitor, WithLockHoldsTheLockForTheCallAndGivesItsResult )
{
    monitor m;
    int  value{ 7 };
    auto const locked_elsewhere{ [ & ] { bool free{}; std::thread{ [ & ] { if ( ( free = m.try_lock() ) ) m.unlock(); } }.join(); return !free; } };

    EXPECT_TRUE ( with_lock( m, locked_elsewhere ) );
    EXPECT_FALSE( locked_elsewhere() );

    int & same{ with_lock( m, [ & ]() -> int & { return value; } ) }; // a reference stays one
    EXPECT_EQ( &same, &value );

    EXPECT_THROW( with_lock( m, [] { throw 1; } ), int );
    EXPECT_FALSE( locked_elsewhere() );

    // arguments, a member function and a data member, as std::invoke takes them
    struct counter
    {
        int count{ 0 };
        int add( int const by ) noexcept { return count += by; }
    } c;
    EXPECT_EQ( with_lock( m, []( int const a, int const b ) { return a - b; }, 5, 3 ), 2 );
    EXPECT_EQ( with_lock( m, &counter::add, c , 4 ), 4 );
    EXPECT_EQ( with_lock( m, &counter::add, &c, 4 ), 8 );
    static_assert( std::is_same_v<decltype( with_lock( m, &counter::count, c ) ), int> ); // a copy: read under the lock
    EXPECT_EQ( with_lock( m, &counter::count, c ), 8 );

    std::recursive_mutex other; // whatever std::scoped_lock takes
    EXPECT_EQ( with_lock( other, &counter::count, c ), 8 );

    static_assert(  noexcept( with_lock( m, &counter::add, c, 1 ) ) );
    static_assert(  noexcept( with_lock( m, [] () noexcept {} ) ) );
    static_assert( !noexcept( with_lock( m, [] {}             ) ) );
}

TEST( Monitor, WaitRechecksAfterAnUnrelatedNotify )
{
    // A notify without the state having changed (what a spurious wake-up looks like to the
    // waiter) must not release the wait.
    monitor m;
    bool ready{ false };
    std::atomic<bool> released{ false };
    std::thread waiter{ [ & ] {
        monitor::lock_t lock{ m };
        m.wait( lock, [ & ] { return ready; } );
        released = true;
    } };
    for ( int i{ 0 }; i < 20; ++i )
    {
        m.notify_all();
        m.notify_one();
        std::this_thread::sleep_for( 2ms );
    }
    EXPECT_FALSE( released );
    m.change( [ & ] { ready = true; } );
    waiter.join();
    EXPECT_TRUE( released );
}

TEST( Monitor, TimedWaitExpires )
{
    monitor m;
    monitor::lock_t lock{ m };
    auto const start{ steady::now() };
    EXPECT_FALSE( m.wait_for( lock, 50ms, [] { return false; } ) );
    EXPECT_GE( steady::now() - start, 50ms - timer_slack );
    EXPECT_TRUE( lock.owns_lock() );

    auto const deadline{ steady::now() + 30ms };
    EXPECT_FALSE( m.wait_until( lock, deadline, [] { return false; } ) );
    EXPECT_GE( steady::now(), deadline - timer_slack );
}

TEST( Monitor, TimedWaitReturnsTheConditionsValueWhenTheLimitIsNotPositive )
{
    monitor m;
    monitor::lock_t lock{ m };
    EXPECT_TRUE ( m.wait_for( lock,  0ms, [] { return true ; } ) );
    EXPECT_FALSE( m.wait_for( lock,  0ms, [] { return false; } ) );
    EXPECT_FALSE( m.wait_for( lock, -5ms, [] { return false; } ) );
}

TEST( Monitor, TimedWaitIsReleasedEarlyByChange )
{
    monitor m;
    bool ready{ false };
    std::thread setter{ [ & ] { std::this_thread::sleep_for( 20ms ); m.change( [ & ] { ready = true; } ); } };
    monitor::lock_t lock{ m };
    auto const start{ steady::now() };
    EXPECT_TRUE( m.wait_for( lock, 10s, [ & ] { return ready; } ) );
    EXPECT_LT( steady::now() - start, 5s );
    lock.unlock();
    setter.join();
}

TEST( Monitor, NotifyOneHandsOutOneTokenPerWaiter )
{
    monitor m;
    int tokens{ 0 };
    std::atomic<int> taken{ 0 };
    constexpr int waiters{ 4 };
    std::vector<std::thread> threads;
    for ( int i{ 0 }; i < waiters; ++i )
        threads.emplace_back( [ & ] {
            monitor::lock_t lock{ m };
            m.wait( lock, [ & ] { return tokens > 0; } );
            --tokens;
            ++taken;
        } );
    for ( int i{ 0 }; i < waiters; ++i )
    {
        {
            std::scoped_lock const lock{ m };
            ++tokens;
        }
        m.notify_one();
    }
    for ( auto & t : threads ) t.join();
    EXPECT_EQ( taken, waiters );
    EXPECT_EQ( tokens, 0 );
}

TEST( Monitor, NotifyAllReleasesManyWaiters )
{
    monitor m;
    bool open{ false };
    std::atomic<int> through{ 0 };
    constexpr int waiters{ 16 };
    std::vector<std::thread> threads;
    for ( int i{ 0 }; i < waiters; ++i )
        threads.emplace_back( [ & ] {
            monitor::lock_t lock{ m };
            m.wait( lock, [ & ] { return open; } );
            ++through;
        } );
    std::this_thread::sleep_for( 20ms );
    EXPECT_EQ( through, 0 );
    m.change( [ & ] { open = true; } );
    for ( auto & t : threads ) t.join();
    EXPECT_EQ( through, waiters );
}

TEST( Monitor, TimedWaitersExpireWhileUntimedWaitersKeepWaiting )
{
    constexpr int waiters{ 4 }; // of each kind
    monitor m;
    bool open   { false };
    int  untimed{ 0     }; // changed under the lock, so all that are counted wait once the lock is free
    std::atomic<int> timed_out{ 0 };
    std::atomic<int> released { 0 };
    std::vector<std::thread> threads;
    for ( int i{ 0 }; i < waiters; ++i )
        threads.emplace_back( [ & ] {
            monitor::lock_t lock{ m };
            ++untimed;
            m.wait( lock, [ & ] { return open; } );
            ++released;
        } );
    EXPECT_TRUE( sweater::test::wait_for( [ & ] { return with_lock( m, [ & ] { return untimed; } ) == waiters; } ) );
    for ( int i{ 0 }; i < waiters; ++i )
        threads.emplace_back( [ & ] {
            monitor::lock_t lock{ m };
            if ( m.wait_for( lock, 30ms, [ & ] { return open; } ) ) ++released;
            else                                                    ++timed_out;
        } );
    EXPECT_TRUE( sweater::test::wait_for( [ & ] { return timed_out == waiters; } ) );
    EXPECT_EQ( released, 0 );
    m.change( [ & ] { open = true; } );
    for ( auto & t : threads ) t.join();
    EXPECT_EQ( timed_out, waiters );
    EXPECT_EQ( released , waiters );
}

TEST( Monitor, TheLongestLimitsWait )
{
    // now() + the limit does not fit the clock.
    auto const waits{ []( auto const limit )
    {
        monitor m;
        bool done{ false };
        std::thread setter{ [ & ] { std::this_thread::sleep_for( 50ms ); m.change( [ & ] { done = true; } ); } };
        bool result;
        {
            monitor::lock_t lock{ m };
            result = m.wait_for( lock, limit, [ & ] { return done; } );
            m.wait( lock, [ & ] { return done; } );
        }
        setter.join();
        return result;
    } };
    EXPECT_TRUE( waits( std::chrono::nanoseconds::max() ) );
    EXPECT_TRUE( waits( std::chrono::seconds    ::max() ) );
    EXPECT_TRUE( waits( std::chrono::hours      ::max() ) );
    EXPECT_TRUE( waits( std::chrono::duration<double>{ 1e300 } ) );

    monitor m;
    monitor::lock_t lock{ m };
    EXPECT_FALSE( m.wait_for( lock, std::chrono::nanoseconds::min(), [] { return false; } ) );
    EXPECT_FALSE( m.wait_for( lock, std::chrono::hours      ::min(), [] { return false; } ) );
}

#ifdef SWEATER_TEST_WRAPS_COND_BROADCAST
namespace
{
    std::atomic<std::atomic<bool> const *> p_freed            { nullptr };
    std::atomic<bool>                      notified_when_freed{ false   };
} // anonymous namespace

extern "C" int __real_pthread_cond_broadcast( pthread_cond_t * );
extern "C" int __wrap_pthread_cond_broadcast( pthread_cond_t * const p_condition )
{
    if ( auto const * const freed{ p_freed.load() } )
    {
        std::this_thread::sleep_for( 100ms ); // the notifying thread is preempted here
        if ( freed->load() )
        {
            notified_when_freed = true;
            return 0;
        }
    }
    return __real_pthread_cond_broadcast( p_condition );
}

// The waiter may free the monitor as soon as it sees the change, so change() must
// not touch the monitor once the waiter can see it.
TEST( Monitor, AWaiterMayFreeTheMonitorAfterTheChange )
{
    struct job
    {
        monitor m;
        bool    done{ false };
    };
    std::atomic<bool> freed{ false };
    p_freed = &freed;
    auto * const p_job{ new job };
    std::thread changer{ [ p_job ] { p_job->m.change( [ p_job ] { p_job->done = true; } ); } };
    std::this_thread::sleep_for( 30ms ); // the changer is in its notification
    {
        monitor::lock_t lock{ p_job->m };
        p_job->m.wait( lock, [ p_job ] { return p_job->done; } );
    }
    delete p_job;
    freed = true;
    changer.join();
    p_freed = nullptr;
    EXPECT_FALSE( notified_when_freed );
}
#endif // SWEATER_TEST_WRAPS_COND_BROADCAST

TEST( Monitor, LocksLikeAMutex )
{
    monitor m;
    {
        std::scoped_lock const lock{ m };
        std::atomic<bool> got{ true };
        std::thread t{ [ & ] { got = m.try_lock(); } };
        t.join();
        EXPECT_FALSE( got );
    }
    EXPECT_TRUE( m.try_lock() );
    m.unlock();
}

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
