//==============================================================================
// Fired work that the generic pool's queue has no memory for: the caller is told,
// and the work is destroyed. (Linux only: --wrap makes the nothrow operator
// new, which only the queues use, fail for the thread that asks for it.)
//==============================================================================

#include <psi/sweater/sweater.hpp>

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <new>
#include <thread>
#include <vector>
//------------------------------------------------------------------------------
namespace
{
    thread_local bool refuse_memory{ false };
} // anonymous namespace

// operator new( std::size_t, std::nothrow_t const & )
extern "C" void * __real__ZnwmRKSt9nothrow_t( std::size_t, std::nothrow_t const & ) noexcept;
extern "C" void * __wrap__ZnwmRKSt9nothrow_t( std::size_t const size, std::nothrow_t const & nothrow ) noexcept { return refuse_memory ? nullptr : __real__ZnwmRKSt9nothrow_t( size, nothrow ); }

namespace psi::sweater
{
//------------------------------------------------------------------------------

namespace
{
    constexpr int items{ 5'000 }; // more than the queue has places for from the start

    // Holds every worker, so that the queue only grows, and refuses it the memory.
    // Returns how many of the items fire( i ) could not hand over.
    template <typename Fire>
    int refused( shop & work_shop, std::atomic<bool> & release, Fire && fire )
    {
        for ( unsigned i{ 0 }; i < test::worker_threads( work_shop ); ++i )
            EXPECT_TRUE( work_shop.fire_and_forget( [ &release ]() noexcept { release.wait( false ); } ) );
        int result{ 0 };
        for ( int i{ 0 }; i < items; ++i )
        {
            refuse_memory = true;
            auto const fired{ fire( i ) };
            refuse_memory = false;
            result += !fired;
        }
        return result;
    }
} // anonymous namespace

TEST( RefusedWork, IsDestroyed )
{
    shop work_shop;
    if ( test::worker_threads( work_shop ) == 0 )
        GTEST_SKIP() << "without workers fired work is not queued";
    std::atomic<bool> release{ false };
    test::releases_on_exit const releases{ release };
    auto const captured{ std::make_shared<int>( 1 ) };
    // In the buffer of the item, and too large for it.
    auto const small{ refused( work_shop, release, [ & ]( int ) { return work_shop.fire_and_forget( [ captured                                    ]() noexcept {                             } ); } ) };
    auto const large{ refused( work_shop, release, [ & ]( int ) { return work_shop.fire_and_forget( [ captured, data = std::array<char, 200>{} ]() noexcept { static_cast<void>( data ); } ); } ) };
    EXPECT_GT( small, 0 );
    EXPECT_GT( large, 0 );
    release = true;
    release.notify_all();
    ASSERT_TRUE( wait_until_idle( test::patience ) );
    EXPECT_EQ( captured.use_count(), 1 );
}

TEST( RefusedWork, FailsItsFuture )
{
    shop work_shop;
    if ( test::worker_threads( work_shop ) == 0 )
        GTEST_SKIP() << "without workers fired work is not queued";
    std::atomic<bool> release{ false };
    test::releases_on_exit const releases{ release };
    std::atomic<int > failed { 0     };
    std::atomic<int > ran    { 0     };
    std::atomic<bool> done   { false };
    // On a thread of its own: an abandoned result would block the assignment of the
    // future for ever.
    std::thread{ [ & ]
    {
        std::vector<thrd_lite::future<int>> futures( items );
        refused( work_shop, release, [ & ]( int const i ) { futures[ static_cast<std::size_t>( i ) ] = work_shop.dispatch_lite( []() noexcept { return 1; } ); return true; } );
        release = true;
        release.notify_all();
        for ( auto & future : futures )
        {
            try { ran += future.get(); }
            catch ( std::bad_alloc const & ) { ++failed; }
        }
        futures.clear();
        done = true;
    } }.detach();
    if ( !test::wait_for( [ &done ] { return done.load(); } ) )
    {
        std::fputs( "a refused dispatch_lite() hangs\n", stderr );
        std::_Exit( 1 ); // the thread uses the locals
    }
    EXPECT_GT( failed, 0 );
    EXPECT_EQ( failed + ran, items );
}

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
