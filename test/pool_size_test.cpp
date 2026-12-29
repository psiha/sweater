//==============================================================================
// The number of threads of the generic pool: what is left when one of them
// cannot be started, and what set_max_allowed_threads() starts and stops.
//
// The test is linked with --wrap=pthread_create, so that it can count the
// threads that a pool starts and refuse them, and with --wrap for the functions
// that its queue allocates with (operator new does not go through them).
//==============================================================================

#include <psi/sweater/impls/generic.hpp>

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iterator>
#include <limits>
#include <memory>
#include <new>

#include <pthread.h>

namespace
{
    std::atomic<int> threads_started{ 0                               };
    std::atomic<int> threads_allowed{ std::numeric_limits<int>::max() }; // pthread_create() fails after that many more
    thread_local int blocks_allowed { std::numeric_limits<int>::max() }; // and malloc() and posix_memalign(), for this thread
} // anonymous namespace

extern "C" int __real_pthread_create( pthread_t *, pthread_attr_t const *, void * (*)( void * ), void * );
extern "C" int __wrap_pthread_create( pthread_t * const p_thread, pthread_attr_t const * const p_attributes, void * ( * const start )( void * ), void * const argument )
{
    if ( threads_allowed.fetch_sub( 1 ) <= 0 )
        return EAGAIN;
    ++threads_started;
    return __real_pthread_create( p_thread, p_attributes, start, argument );
}
extern "C" void * __real_malloc( std::size_t );
extern "C" void * __wrap_malloc( std::size_t const size ) { return ( blocks_allowed-- > 0 ) ? __real_malloc( size ) : nullptr; }
extern "C" int __real_posix_memalign( void **, std::size_t, std::size_t );
extern "C" int __wrap_posix_memalign( void ** const p_block, std::size_t const alignment, std::size_t const size )
{
    return ( blocks_allowed-- > 0 ) ? __real_posix_memalign( p_block, alignment, size ) : ENOMEM;
}

//------------------------------------------------------------------------------
namespace psi::sweater::generic
{
//------------------------------------------------------------------------------

namespace
{
    // While it exists, only this many more threads can be started.
    struct allows_threads
    {
        explicit allows_threads( int const count ) noexcept { threads_allowed = count; }
        ~allows_threads() noexcept { threads_allowed = std::numeric_limits<int>::max(); }
    }; // struct allows_threads

    // A thread that was joined can still be listed for a moment.
    auto threads_of_the_process() { return std::distance( std::filesystem::directory_iterator{ "/proc/self/task" }, {} ); }

    void run_nothing( void * ) noexcept {}

    ::testing::AssertionResult spreads( shop & work_shop )
    {
        std::atomic<std::uint32_t> iterations{ 0 };
        work_shop.spread_the_sweat( 1000, [ & ]( auto const start, auto const end ) noexcept { iterations += end - start; } );
        if ( iterations != 1000 )
            return ::testing::AssertionFailure() << iterations << " of 1000 iterations ran";
        return ::testing::AssertionSuccess();
    }

    // Whether the shop runs a spread and an item.
    ::testing::AssertionResult works( shop & work_shop )
    {
        if ( auto const spread{ spreads( work_shop ) }; !spread )
            return spread;
        if ( auto future{ work_shop.dispatch( []() noexcept { return 42; } ) }; future.get() != 42 )
            return ::testing::AssertionFailure() << "a wrong result";
        return ::testing::AssertionSuccess();
    }
} // anonymous namespace

// The workers that were started before the one that could not be are stopped
// before their shop is gone.
TEST( PoolSize, AConstructorThatCannotStartAThreadLeavesNoneBehind )
{
    auto const workers{ static_cast<int>( test::worker_threads( shop{} ) ) };
    if ( workers < 2 )
        GTEST_SKIP() << "needs at least 2 workers besides the caller";
    auto const threads_before{ threads_of_the_process() };
    {
        allows_threads const all_but_one{ workers - 1 };
        EXPECT_THROW( std::make_unique<shop>(), std::exception );
    }
    EXPECT_TRUE( test::wait_for( [ & ] { return threads_of_the_process() <= threads_before; } ) ) << threads_of_the_process() - threads_before << " threads are left";
}

#if PSI_SWEATER_EXACT_WORKER_SELECTION // without it the workers share one queue and need nothing of it
// Each worker has a part of the queue, which is allocated before its thread
// starts. No thread may start without it.
TEST( PoolSize, AConstructorWithoutMemoryForItsQueueThrows )
{
    auto const threads_before{ threads_of_the_process() };
    auto       failures      { 0 };
    for ( auto blocks{ 0 }, refused{ 1 }; refused; ++blocks )
    {
        std::unique_ptr<shop> p_shop;
        blocks_allowed = blocks;
        try { p_shop = std::make_unique<shop>(); } catch ( std::bad_alloc const & ) {}
        refused        = ( blocks_allowed < 0 );
        blocks_allowed = std::numeric_limits<int>::max();
        failures      += !p_shop;
        if ( p_shop )
        {
            EXPECT_TRUE( works( *p_shop ) ) << blocks << " blocks";
        }
    }
    EXPECT_GT( failures, 0 );
    EXPECT_TRUE( test::wait_for( [ & ] { return threads_of_the_process() <= threads_before; } ) ) << threads_of_the_process() - threads_before << " threads are left";
}
#endif // PSI_SWEATER_EXACT_WORKER_SELECTION

// The shop has no threads then: a spread runs on its caller, what is fired is
// refused, and the next call that can start them brings them back.
TEST( PoolSize, AShopThatCannotStartAThreadStaysUsable )
{
    shop work_shop;
    auto const threads{ work_shop.number_of_workers() };
    if ( threads < 4 )
        GTEST_SKIP() << "needs at least 3 workers besides the caller";
    auto const captured{ std::make_shared<int>( 1 ) };
    for ( auto const started : { 0, 1 } )
    {
        {
            allows_threads const too_few{ started };
            EXPECT_THROW( work_shop.set_max_allowed_threads( static_cast<hardware_concurrency_t>( threads - 1 ) ), std::exception );
        }
        EXPECT_EQ( test::worker_threads( work_shop ), 0U );
        EXPECT_TRUE( spreads( work_shop ) );
        EXPECT_FALSE( work_shop.fire_and_forget( [ captured ]() noexcept {} ) );
        EXPECT_FALSE( work_shop.fire_and_forget( [ captured, large = std::array<char, 1024>{} ]() noexcept { (void)large; } ) );
        EXPECT_THROW( work_shop.dispatch     ( [ captured ]() noexcept { return 1; } ).get(), std::bad_alloc );
        EXPECT_THROW( work_shop.dispatch_lite( [ captured ]() noexcept { return 1; } ).get(), std::bad_alloc );
        EXPECT_FALSE( work_shop.submit_raw<&run_nothing>( nullptr ) );
        EXPECT_EQ( captured.use_count(), 1 ); // the refused work is gone
        work_shop.set_max_allowed_threads( threads );
        EXPECT_EQ( work_shop.number_of_workers(), threads );
        EXPECT_TRUE( works( work_shop ) );
    }
}

// The caller of a spread may be a thread besides a worker for each CPU. A limit set
// at compile time holds for that too.
TEST( PoolSize, OneThreadMoreThanTheCpus )
{
    shop work_shop;
    auto const threads{ static_cast<hardware_concurrency_t>( thrd_lite::get_hardware_concurrency_max() + PSI_SWEATER_USE_CALLER_THREAD ) };
    work_shop.set_max_allowed_threads( threads );
    EXPECT_EQ( work_shop.number_of_workers(), PSI_SWEATER_MAX_HARDWARE_CONCURRENCY ? std::min<hardware_concurrency_t>( threads, PSI_SWEATER_MAX_HARDWARE_CONCURRENCY ) : threads );
    EXPECT_TRUE( works( work_shop ) );
}

// The threads stay, and with them their priority and their CPUs.
TEST( PoolSize, TheSameNumberOfThreadsStartsNone )
{
    shop work_shop;
    auto const started{ threads_started.load() };
    work_shop.set_max_allowed_threads( work_shop.number_of_workers() );
    EXPECT_EQ( threads_started.load(), started );
    EXPECT_TRUE( works( work_shop ) );
}

TEST( PoolSize, NoThreadsCountAsOne )
{
    shop work_shop;
    {
        allows_threads const a_few{ 4 }; // the number must not wrap
        EXPECT_NO_THROW( work_shop.set_max_allowed_threads( 0 ) );
    }
    EXPECT_EQ( work_shop.number_of_workers(), 1U );
    EXPECT_TRUE( works( work_shop ) );
}

//------------------------------------------------------------------------------
} // namespace psi::sweater::generic
//------------------------------------------------------------------------------
