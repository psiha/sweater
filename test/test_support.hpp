////////////////////////////////////////////////////////////////////////////////
//
// Helpers that several tests of the pool use: waiting for a condition that
// another thread brings about, waiting for a shop to run out of items, and
// releasing blocked work when a test ends, also when it ends on a failed
// assertion, and a coroutine that nobody waits for.
//
////////////////////////////////////////////////////////////////////////////////
#pragma once

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <coroutine>
#include <exception>
#include <thread>
//------------------------------------------------------------------------------
namespace psi::sweater::test
{
//------------------------------------------------------------------------------

// How long a test waits for something that has to happen: long enough for a
// loaded CI machine, short enough to fail a hang in minutes rather than at the
// timeout of ctest.
inline constexpr std::chrono::seconds patience{ 30 };

// Whether the test runs under ThreadSanitizer, which makes everything many times
// slower: a check of how the work happens to be divided between the threads then
// says nothing about the pool.
#if defined( __SANITIZE_THREAD__ )
inline constexpr bool thread_sanitizer{ true };
#elif defined( __has_feature )
inline constexpr bool thread_sanitizer{ __has_feature( thread_sanitizer ) };
#else
inline constexpr bool thread_sanitizer{ false };
#endif

// Polls `predicate`, sleeping between the polls. False if it did not hold by
// the deadline.
template <typename Predicate>
bool wait_for
(
    Predicate                       const & predicate,
    std::chrono::steady_clock::duration const timeout = patience,
    std::chrono::steady_clock::duration const poll    = std::chrono::microseconds{ 200 }
)
{
    auto const deadline{ std::chrono::steady_clock::now() + timeout };
    while ( !predicate() )
    {
        if ( std::chrono::steady_clock::now() >= deadline )
            return false;
        std::this_thread::sleep_for( poll );
    }
    return true;
}

// The same, yielding the CPU between the polls instead of sleeping: for
// conditions that are expected to come within microseconds.
template <typename Predicate>
bool spin_for( Predicate const & predicate, std::chrono::steady_clock::duration const timeout = patience )
{
    auto const deadline{ std::chrono::steady_clock::now() + timeout };
    while ( !predicate() )
    {
        if ( std::chrono::steady_clock::now() >= deadline )
            return false;
        std::this_thread::yield();
    }
    return true;
}

// Success once the shop has no items left, failure (saying how many are left)
// if it still has some after the patience ran out.
template <typename Shop>
::testing::AssertionResult settles( Shop const & work_shop )
{
    if ( wait_for( [ & ] { return work_shop.number_of_items() == 0; } ) )
        return ::testing::AssertionSuccess();
    return ::testing::AssertionFailure() << work_shop.number_of_items() << " items left in the shop";
}

// The threads of the pool that run fired work and the pieces of spreads (the
// generic pool counts the calling thread of a spread as a worker, where it
// takes part). None for a generic pool with a parallelism of one, whose one
// worker only runs what is fired.
template <typename Shop>
unsigned worker_threads( Shop const & work_shop ) noexcept
{
#ifdef PSI_SWEATER_USE_CALLER_THREAD
    unsigned const caller_thread{ PSI_SWEATER_USE_CALLER_THREAD };
#else
    unsigned const caller_thread{ 0 };
#endif
    return static_cast<unsigned>( work_shop.number_of_workers() ) - caller_thread;
}

// Raises the flag the blocked work waits on when it goes out of scope, so a
// failed assertion cannot leave the work blocked while the shop's destructor
// waits for it. Declare it after the flag and the shop, so that it is
// destroyed first.
struct releases_on_exit
{
    std::atomic<bool> & flag;
    ~releases_on_exit() noexcept
    {
        flag.store( true, std::memory_order_release );
        flag.notify_all();
    }
};

// The return type of a coroutine that starts at once and that nobody waits for.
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

//------------------------------------------------------------------------------
} // namespace psi::sweater::test
//------------------------------------------------------------------------------
