//==============================================================================
// The coroutine side of the generic pool: shop::schedule() moves the awaiting
// coroutine onto one of the pool's workers, without an allocation.
//==============================================================================

#include <psi/sweater/impls/generic.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <new>
#include <thread>

// Every allocation of the process is counted, so that a test can tell that a
// stretch of work allocated nothing. Not under a sanitizer, which brings its
// own operator new.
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
    std::atomic<std::uint64_t> allocations{ 0 };
} // anonymous namespace

#if SWEATER_TEST_COUNTS_ALLOCATIONS

void * operator new( std::size_t const size )
{
    allocations.fetch_add( 1, std::memory_order_relaxed );
    if ( auto const p{ std::malloc( size ? size : 1 ) } )
        return p;
    throw std::bad_alloc{};
}
void * operator new( std::size_t const size, std::nothrow_t const & ) noexcept
{
    allocations.fetch_add( 1, std::memory_order_relaxed );
    return std::malloc( size ? size : 1 );
}
void operator delete( void * const p                       ) noexcept { std::free( p ); }
void operator delete( void * const p, std::size_t          ) noexcept { std::free( p ); }
void operator delete( void * const p, std::nothrow_t const & ) noexcept { std::free( p ); }
#endif // SWEATER_TEST_COUNTS_ALLOCATIONS

//------------------------------------------------------------------------------
namespace psi::sweater::generic
{
//------------------------------------------------------------------------------

namespace
{
    // A coroutine that starts at once and that nobody awaits: the test waits
    // on a flag that the coroutine sets at its end.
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

    struct outcome
    {
        std::thread::id   before;
        std::thread::id   after ;
        std::atomic<bool> done{ false };

        void wait() const noexcept
        {
            while ( !done.load( std::memory_order_acquire ) )
                done.wait( false, std::memory_order_acquire );
        }
    };

    // Hops onto the pool `hops` times and records the thread it started and
    // ended on. The thread is read again after every hop, never kept from
    // before one.
    detached hop( shop & pool, std::uint32_t const hops, outcome & result )
    {
        result.before = std::this_thread::get_id();
        for ( std::uint32_t hop{ 0 }; hop < hops; ++hop )
            co_await pool.schedule();
        result.after = std::this_thread::get_id();
        result.done.store( true, std::memory_order_release );
        result.done.notify_one();
    }

    bool settles( shop const & pool )
    {
        for ( int tries{ 0 }; tries < 5000; ++tries )
        {
            if ( pool.number_of_items() == 0 )
                return true;
            std::this_thread::sleep_for( std::chrono::milliseconds{ 1 } );
        }
        return false;
    }
} // anonymous namespace

TEST( Schedule, ResumesTheCoroutineOnAWorker )
{
    shop pool;
    if ( pool.number_of_workers() < 2 )
        GTEST_SKIP() << "the pool has no worker besides the calling thread";
    outcome result;
    hop( pool, 1, result );
    result.wait();
    EXPECT_EQ( result.before, std::this_thread::get_id() );
    EXPECT_NE( result.after , std::this_thread::get_id() );
    EXPECT_TRUE( settles( pool ) );
}

// A hop queues an item that holds the coroutine handle and nothing else, so,
// once the queues have their blocks, hopping allocates nothing. Every hop
// returns to the worker's loop before the next one starts, so a long chain of
// hops does not grow any stack either.
TEST( Schedule, HopsAllocateNothing )
{
    if ( !SWEATER_TEST_COUNTS_ALLOCATIONS )
        GTEST_SKIP() << "allocations are not counted under a sanitizer";
    shop pool;
    if ( pool.number_of_workers() < 2 )
        GTEST_SKIP() << "the pool has no worker besides the calling thread";
    {
        outcome warm_up;
        hop( pool, 20'000, warm_up );
        warm_up.wait();
    }
    ASSERT_TRUE( settles( pool ) );
    outcome result;
    auto const frame_and_more{ allocations.load( std::memory_order_relaxed ) };
    hop( pool, 100'000, result ); // allocates the coroutine's frame, and nothing for the hops
    result.wait();
    auto const allocated{ allocations.load( std::memory_order_relaxed ) - frame_and_more };
    EXPECT_EQ( allocated, 1U );
    EXPECT_TRUE( settles( pool ) );
}

// With a parallelism of one the pool has no workers: the coroutine goes on
// on the calling thread, as a spread runs on its caller alone.
TEST( Schedule, StaysOnTheCallerWithoutWorkers )
{
    shop pool;
    pool.set_max_allowed_threads( 1 );
    outcome result;
    hop( pool, 3, result );
    ASSERT_TRUE( result.done.load( std::memory_order_acquire ) );
    EXPECT_EQ( result.after, std::this_thread::get_id() );
}

// Many coroutines hopping at once, from several threads: every hop resumes
// its coroutine exactly once (a lost or doubled resume hangs or crashes).
// Fewer hops under a sanitizer: every worker fires into the queue of the same
// worker, whose spin lock the sanitizer makes very slow to pass around.
TEST( Schedule, ManyCoroutinesHopConcurrently )
{
    shop pool;
    constexpr std::uint32_t hops{ SWEATER_TEST_COUNTS_ALLOCATIONS ? 2'000 : 50 };
    constexpr int coroutines{ 64 };
    outcome results[ coroutines ];
    std::thread starters[ 4 ];
    for ( int t{ 0 }; t < 4; ++t )
        starters[ t ] = std::thread{ [ & , t ] { for ( int c{ t }; c < coroutines; c += 4 ) hop( pool, hops, results[ c ] ); } };
    for ( auto & starter : starters )
        starter.join();
    for ( auto & result : results )
        result.wait();
    EXPECT_TRUE( settles( pool ) );
}

//------------------------------------------------------------------------------
} // namespace psi::sweater::generic
//------------------------------------------------------------------------------
