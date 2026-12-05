//==============================================================================
// Boost.Outcome's coroutine tasks (outcome_tasks.hpp) on the shop that the
// build selects: lazy tasks that await the shop's awaitables and block_on().
// On the single-threaded shop, which has no workers: an eager task and
// block_on().
//==============================================================================

#include <psi/sweater/outcome_tasks.hpp>
#include <psi/sweater/impls/single_threaded.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <exception>
#include <thread>
#include <vector>

// Every allocation of the process is counted, so that a test can tell what a
// stretch of work allocated. Not under a sanitizer, which brings its own
// operator new.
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
    {
        return p;
    }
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
namespace psi::sweater
{
//------------------------------------------------------------------------------

namespace
{
    namespace outcome_ns = thrd_lite::detail::outcome_ns;

    template <typename T> using result  = outcome_ns::result <T>;
    template <typename T> using outcome = outcome_ns::outcome<T>;

    // Hops onto the pool, records the thread it runs on there, counts `hits`
    // with a spread and adds the results of two children awaited together.
    outcome_awaitables::lazy<result<std::uint64_t>> count_on_the_pool( shop & pool, std::vector<std::uint32_t> & hits, std::thread::id & ran_on )
    {
        co_await pool.schedule();
        ran_on = std::this_thread::get_id();
        co_await pool.spread_async( static_cast<shop::iterations_t>( hits.size() ), [ & ]( shop::iterations_t const begin, shop::iterations_t const end ) noexcept
        {
            for ( auto i{ begin }; i < end; ++i )
            {
                ++hits[ i ];
            }
        } );
        std::uint64_t sum{ 0 };
        for ( auto const hit : hits )
        {
            sum += hit;
        }
        auto const [ two, three ]{ co_await pool.when_all( []() noexcept { return 2; }, []() noexcept { return 3; } ) };
        co_return sum + static_cast<std::uint64_t>( two ) + static_cast<std::uint64_t>( three );
    }

    outcome_awaitables::lazy<result<int>> hop_and_return( shop & pool, int const value )
    {
        co_await pool.schedule();
        co_return value;
    }

    // Awaits ten lazy tasks one after another, each of which hops.
    outcome_awaitables::lazy<result<int>> sum_of_hops( shop & pool )
    {
        int sum{ 0 };
        for ( int value{ 0 }; value < 10; ++value )
        {
            sum += ( co_await hop_and_return( pool, value ) ).value();
        }
        co_return sum;
    }

    // Not a standard exception: Outcome turns those into error codes.
    struct task_failure {};

    outcome_awaitables::atomic_lazy<outcome<int>> throw_on_the_pool( shop & pool, bool const fail )
    {
        co_await pool.schedule();
        if ( fail )
        {
            throw task_failure{};
        }
        co_return 1;
    }

    outcome_awaitables::eager<result<int>> eager_on( single_threaded::shop & pool )
    {
        co_await pool.schedule();
        co_await pool.spread_async( 4, []( single_threaded::shop::iterations_t, single_threaded::shop::iterations_t ) noexcept {} );
        auto const [ value ]{ co_await pool.when_all( []() noexcept { return 7; } ) };
        co_return value;
    }
    outcome_awaitables::lazy<result<int>> run_without_workers( single_threaded::shop & pool, std::thread::id & ran_on )
    {
        co_await pool.schedule();
        ran_on = std::this_thread::get_id();
        co_return 5;
    }
} // anonymous namespace

// A lazy task awaits the pool's three awaitables, and block_on() returns
// what it returned after it ran on a worker.
TEST( OutcomeTasks, ALazyTaskAwaitsThePoolsAwaitables )
{
    shop pool;
    if ( pool.number_of_workers() < 2 )
    {
        GTEST_SKIP() << "the pool has no worker besides the calling thread";
    }
    for ( int repeat{ 0 }; repeat < 100; ++repeat )
    {
        std::vector<std::uint32_t> hits( 1'000, 0 );
        std::thread::id ran_on;
        auto const sum{ block_on( pool, count_on_the_pool( pool, hits, ran_on ) ) };
        ASSERT_TRUE( sum.has_value() );
        ASSERT_EQ( sum.value(), 1'005U );
        ASSERT_NE( ran_on, std::this_thread::get_id() );
    }
}

TEST( OutcomeTasks, ALazyTaskAwaitsLazyTasksThatHop )
{
    shop pool;
    for ( int repeat{ 0 }; repeat < 100; ++repeat )
    {
        auto const sum{ block_on( pool, sum_of_hops( pool ) ) };
        ASSERT_EQ( sum.value(), 45 );
    }
}

// An outcome<T> keeps what the task threw on the worker.
TEST( OutcomeTasks, AnExceptionThrownOnThePoolComesBackInTheOutcome )
{
    shop pool;
    auto const failed{ block_on( pool, throw_on_the_pool( pool, true ) ) };
    ASSERT_TRUE( failed.has_exception() );
    EXPECT_THROW( std::rethrow_exception( failed.exception() ), task_failure );
    EXPECT_EQ( block_on( pool, throw_on_the_pool( pool, false ) ).value(), 1 );
}

TEST( OutcomeTasks, ManyThreadsBlockOnTasksAtOnce )
{
    shop pool;
    constexpr int threads{ 8 };
    constexpr int tasks  { 200 };
    std::atomic<bool> failed{ false };
    std::thread callers[ threads ];
    for ( auto & caller : callers )
    {
        caller = std::thread{ [ & ]
        {
            for ( int task{ 0 }; task < tasks; ++task )
            {
                std::vector<std::uint32_t> hits( 257, 0 );
                std::thread::id ran_on;
                if ( block_on( pool, count_on_the_pool( pool, hits, ran_on ) ).value() != 262 )
                {
                    failed = true;
                }
            }
        } };
    }
    for ( auto & caller : callers )
    {
        caller.join();
    }
    EXPECT_FALSE( failed.load() );
}

// The coroutine that drives the task has its frame on the blocked thread's
// stack: each block_on() allocates the task's frame and nothing else.
TEST( OutcomeTasks, BlockOnAllocatesOnlyTheTasksFrame )
{
    if ( !SWEATER_TEST_COUNTS_ALLOCATIONS )
    {
        GTEST_SKIP() << "allocations are not counted under a sanitizer";
    }
    shop pool;
    for ( int warm_up{ 0 }; warm_up < 200; ++warm_up )
    {
        ASSERT_EQ( block_on( pool, hop_and_return( pool, warm_up ) ).value(), warm_up );
    }
    auto const before{ allocations.load( std::memory_order_relaxed ) };
    constexpr int tasks{ 1'000 };
    for ( int task{ 0 }; task < tasks; ++task )
    {
        ASSERT_EQ( block_on( pool, hop_and_return( pool, task ) ).value(), task );
    }
    EXPECT_EQ( allocations.load( std::memory_order_relaxed ) - before, std::uint64_t{ tasks } );
}

// Without workers the awaitables do not move an eager task, so it ends
// before its creator gets it.
TEST( OutcomeTasks, AnEagerTaskEndsAtOnceOnAShopWithoutWorkers )
{
    single_threaded::shop pool;
    auto task{ eager_on( pool ) };
    ASSERT_TRUE( task.await_ready() );
    EXPECT_EQ( task.await_resume().value(), 7 );
}

TEST( OutcomeTasks, BlockOnRunsATaskOnTheCallingThreadWithoutWorkers )
{
    single_threaded::shop pool;
    std::thread::id ran_on;
    ASSERT_EQ( block_on( pool, run_without_workers( pool, ran_on ) ).value(), 5 );
    EXPECT_EQ( ran_on, std::this_thread::get_id() );
}

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
