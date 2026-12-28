#include <psi/sweater/bulk_scheduler.hpp>
#include <psi/sweater/spread_chunked.hpp>
#include <psi/sweater/sweater.hpp>
#include <psi/sweater/impls/single_threaded.hpp>

#include "affinity_relaunch.hpp"
#include "test_support.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

#ifdef __linux__
#   include <pthread.h>
#   include <sys/resource.h>
#endif

namespace psi::sweater::generic { class shop; } // to tell whether it is the implementation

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
    [[ maybe_unused ]] thread_local bool refuse_allocations{ false }; // the calling thread runs out of memory
} // anonymous namespace

#if SWEATER_TEST_COUNTS_ALLOCATIONS
// GCC pairs a replaced operator delete that calls free() with the operator new
// that it sees inlined at the call site (the tests' factory), and reports a
// mismatch although both are the replacements below.
#if defined( __GNUC__ ) && !defined( __clang__ )
#   pragma GCC diagnostic push
#   pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
void * operator new( std::size_t const size )
{
    allocations.fetch_add( 1, std::memory_order_relaxed );
    if ( auto const p{ refuse_allocations ? nullptr : std::malloc( size ? size : 1 ) } )
    {
        return p;
    }
    throw std::bad_alloc{};
}
void * operator new( std::size_t const size, std::nothrow_t const & ) noexcept
{
    allocations.fetch_add( 1, std::memory_order_relaxed );
    return refuse_allocations ? nullptr : std::malloc( size ? size : 1 );
}
void operator delete( void * const p                       ) noexcept { std::free( p ); }
void operator delete( void * const p, std::size_t          ) noexcept { std::free( p ); }
void operator delete( void * const p, std::nothrow_t const & ) noexcept { std::free( p ); }
#if defined( __GNUC__ ) && !defined( __clang__ )
#   pragma GCC diagnostic pop
#endif
#endif // SWEATER_TEST_COUNTS_ALLOCATIONS

TEST( SweaterSmoke, SpreadTheSweat )
{
    std::atomic<int> sum{ 0 };
    psi::sweater::shop work_shop;
    work_shop.spread_the_sweat( 1000, [&]( auto const start, auto const end ) noexcept
    {
        for ( auto i{ start }; i < end; ++i )
        {
            sum.fetch_add( 1, std::memory_order_relaxed );
        }
    } );
    EXPECT_EQ( sum.load(), 1000 );
}

// Every shop returns something that converts to bool from both: true when the
// work was accepted (shops that never refuse return std::true_type).
TEST( SweaterSmoke, SubmissionsReportAcceptance )
{
    psi::sweater::shop work_shop;
    auto const spread_result{ work_shop.spread_the_sweat( 1, []( auto, auto ) noexcept {} ) };
    static_assert( std::is_convertible_v<decltype( spread_result ), bool> );
    EXPECT_TRUE( spread_result );

    std::atomic<bool> fired{ false };
    auto const fire_result{ work_shop.fire_and_forget( [ &fired ]() noexcept { fired.store( true, std::memory_order_release ); } ) };
    static_assert( std::is_convertible_v<decltype( fire_result ), bool> );
    EXPECT_TRUE( fire_result );
    EXPECT_TRUE( psi::sweater::wait_until_idle( std::chrono::seconds( 30 ) ) );
    EXPECT_TRUE( fired.load( std::memory_order_acquire ) );
}

TEST( SweaterSmoke, BulkSchedulerCallsEveryIndexOnce )
{
    psi::sweater::shop work_shop;
    psi::sweater::bulk_scheduler const scheduler{ work_shop };
    std::atomic<int> runs[ 1000 ]{};
    scheduler.bulk( 1000, [ & ]( std::uint32_t const i ) noexcept { runs[ i ].fetch_add( 1, std::memory_order_relaxed ); } );
    for ( auto const & r : runs )
        EXPECT_EQ( r.load(), 1 );
    scheduler.bulk( 0, []( std::uint32_t ) noexcept { ADD_FAILURE(); } ); // nothing to run
}

TEST( SweaterSmoke, DispatchReturnsValue )
{
    psi::sweater::shop work_shop;
    auto future{ work_shop.dispatch( []() noexcept -> int { return 42; } ) }; // non-const: std::future::get() (native impls) is mutable
    EXPECT_EQ( future.get(), 42 );
}

TEST( SweaterSmoke, DispatchLiteReturnsValue )
{
    psi::sweater::shop work_shop;
    auto future{ work_shop.dispatch_lite( []() noexcept -> int { return 42; } ) };
    EXPECT_EQ( future.get(), 42 );
}

TEST( SweaterSmoke, DispatchLiteVoidResult )
{
    psi::sweater::shop work_shop;
    auto future{ work_shop.dispatch_lite( []() noexcept {} ) };
    future.get(); // must not throw
}

// "For ever": now() + the timeout does not fit the clock.
TEST( SweaterSmoke, WaitUntilIdleTakesTheLongestTimeout )
{
    psi::sweater::shop work_shop;
    std::atomic<bool> done{ false };
    ASSERT_TRUE( work_shop.fire_and_forget( [ &done ]() noexcept
    {
        std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
        done.store( true, std::memory_order_release );
    } ) );
    EXPECT_TRUE( psi::sweater::wait_until_idle( std::chrono::steady_clock::duration::max() ) );
    EXPECT_TRUE( done.load( std::memory_order_acquire ) );
    EXPECT_TRUE( psi::sweater::test::wait_for( [ &done ] { return done.load( std::memory_order_acquire ); } ) );
}

TEST( SweaterSmoke, DispatchLiteIntoASlot )
{
    psi::sweater::shop work_shop;
    psi::thrd_lite::result_slot<int> number;
    for ( int value{ 0 }; value < 1'000; ++value )
    {
        work_shop.dispatch_lite( number, [ value ]() noexcept { return value; } );
        ASSERT_EQ( number.get(), value );
    }
    work_shop.dispatch_lite( number, []() -> int { throw std::runtime_error{ "boom" }; } );
    EXPECT_THROW( number.get(), std::runtime_error );

    std::atomic<bool> ran{ false };
    psi::thrd_lite::result_slot<void> nothing;
    work_shop.dispatch_lite( nothing, [ &ran ]() noexcept { ran.store( true, std::memory_order_relaxed ); } );
    nothing.get();
    EXPECT_TRUE( ran.load( std::memory_order_relaxed ) );
}

namespace
{
    // Work whose move constructor throws: it cannot be handed to the pool.
    struct throwing_move
    {
        throwing_move() = default;
        throwing_move( throwing_move && ) { throw std::runtime_error{ "move" }; }
        int operator()() const noexcept { return 1; }
    }; // struct throwing_move

    // The generic pool's work items cannot hold work that throws when moved,
    // so that pool is not asked.
    template <typename Shop>
    bool check_failure_to_queue( Shop & work_shop )
    {
        if constexpr ( std::is_same_v<Shop, psi::sweater::generic::shop> )
        {
            return false;
        }
        else
        {
            psi::thrd_lite::result_slot<int> number;
            work_shop.dispatch_lite( number, throwing_move{} );
            EXPECT_THROW( number.get(), std::runtime_error );
            work_shop.dispatch_lite( number, []() noexcept { return 5; } );
            EXPECT_EQ( number.get(), 5 );
            return true;
        }
    }
} // anonymous namespace

// Work that cannot be handed to the pool arrives in the slot as an exception
// instead of ending the program, and the slot is usable afterwards.
TEST( SweaterSmoke, DispatchLiteIntoASlotDeliversAFailureToQueueTheWork )
{
    psi::sweater::shop work_shop;
    if ( !check_failure_to_queue( work_shop ) )
        GTEST_SKIP() << "the generic pool's work items cannot hold work that throws when moved";
}

namespace
{
    // Work that is too large for the small buffer of a work item.
    template <bool nothrow_move>
    struct large_work
    {
        large_work() = default;
        large_work( large_work && ) noexcept( nothrow_move ) { if constexpr ( !nothrow_move ) throw std::runtime_error{ "move" }; }
        void operator()() const noexcept {}
        char data[ 200 ]{};
    }; // struct large_work
    struct small_work { void operator()() const noexcept {} };

    template <typename Shop, typename Work>
    constexpr bool fires_noexcept{ noexcept( std::declval<Shop &>().fire_and_forget( std::declval<Work>() ) ) };
    template <typename Shop, typename Work, typename After>
    constexpr bool fires_with_after_noexcept{ noexcept( std::declval<Shop &>().fire_with_after( std::declval<Work>(), std::declval<After>() ) ) };

    template <typename Shop>
    void check_failure_to_fire( Shop & work_shop )
    {
        // The generic pool reports a large item that gets no memory with an
        // exception, the others return false.
        constexpr bool throws_without_memory{ std::is_same_v<Shop, psi::sweater::generic::shop> };

        static_assert( fires_noexcept<Shop, small_work       >                           );
        static_assert( fires_noexcept<Shop, large_work<true >> != throws_without_memory );
        static_assert( !fires_noexcept<Shop, large_work<false>>                          );
        EXPECT_THROW( (void)work_shop.fire_and_forget( large_work<false>{} ), std::runtime_error );

        if constexpr ( requires { work_shop.fire_with_after( small_work{}, small_work{} ); } ) // not on every shop
        {
            static_assert( fires_with_after_noexcept<Shop, small_work       , small_work       >                           );
            static_assert( fires_with_after_noexcept<Shop, large_work<true >, small_work       > != throws_without_memory );
            static_assert( !fires_with_after_noexcept<Shop, small_work      , large_work<false>>                           );
            EXPECT_THROW( (void)work_shop.fire_with_after( large_work<false>{}, small_work{} ), std::runtime_error );
        }
    }
} // anonymous namespace

// An exception from the construction of the item reaches the caller, and the item
// is not counted.
TEST( SweaterSmoke, FiringWorkThatThrowsWhenMovedThrows )
{
    psi::sweater::shop work_shop;
    ASSERT_TRUE( psi::sweater::wait_until_idle( std::chrono::seconds( 30 ) ) ); // the work of earlier cases may still be ending on detached threads
    check_failure_to_fire( work_shop );
    EXPECT_EQ( psi::sweater::in_flight_count(), 0U );
    EXPECT_TRUE( work_shop.fire_and_forget( large_work<true>{} ) );
    EXPECT_TRUE( psi::sweater::wait_until_idle( std::chrono::seconds( 30 ) ) );
}

// Without memory for the item the caller is told, the work is destroyed and the
// program goes on.
TEST( SweaterSmoke, FiringWorkWithoutMemoryFails )
{
    if ( !SWEATER_TEST_COUNTS_ALLOCATIONS )
        GTEST_SKIP() << "allocations are not replaced under a sanitizer";

    struct refuses_allocations
    {
         refuses_allocations() noexcept { refuse_allocations = true ; }
        ~refuses_allocations() noexcept { refuse_allocations = false; }
    };
    psi::sweater::shop work_shop;
    ASSERT_TRUE( psi::sweater::wait_until_idle( std::chrono::seconds( 30 ) ) );
    auto const captured{ std::make_shared<int>( 1 ) };
    {
        bool fired;
        try
        {
            refuses_allocations const no_memory;
            fired = work_shop.fire_and_forget( [ captured, large = large_work<true>{} ]() noexcept { large(); } );
        }
        catch ( std::bad_alloc const & ) // the generic pool
        {
            fired = false;
        }
        EXPECT_FALSE( fired );
    }
    EXPECT_EQ( captured.use_count(), 1 );
    EXPECT_EQ( psi::sweater::in_flight_count(), 0U );

    psi::thrd_lite::result_slot<int> number;
    {
        refuses_allocations const no_memory;
        work_shop.dispatch_lite( number, [ captured, large = large_work<true>{} ]() noexcept { large(); return 1; } );
    }
    EXPECT_THROW( number.get(), std::bad_alloc );
    EXPECT_EQ( captured.use_count(), 1 );
}

namespace
{
    template <typename Shop>
    void check_every_kind_of_work( Shop & work_shop )
    {
        // Work that changes its own state.
        std::atomic<unsigned> calls{ 0 };
        work_shop.spread_the_sweat( 1, [ &calls, own = 0U ]( auto, auto ) mutable noexcept { ++own; calls += own; } );
        EXPECT_EQ( calls.load(), 1U );

        // Work that returns a reference.
        int referred{ 1 };
        psi::thrd_lite::result_slot<int &> slot;
        work_shop.dispatch_lite( slot, [ &referred ]() noexcept -> int & { return referred; } );
        slot.get() = 2;
        EXPECT_EQ( referred, 2 );
        if constexpr ( requires { work_shop.dispatch_lite( []() noexcept { return 1; } ); } )
        {
            auto future{ work_shop.dispatch_lite( [ &referred ]() noexcept -> int & { return referred; } ) };
            future.get() = 3;
            EXPECT_EQ( referred, 3 );
        }
    }
} // anonymous namespace

TEST( SweaterSmoke, TakesEveryKindOfWork )
{
    psi::sweater::shop                  work_shop;
    psi::sweater::single_threaded::shop single_threaded_shop;
    check_every_kind_of_work( work_shop            );
    check_every_kind_of_work( single_threaded_shop );
}

namespace
{
    // Counts its copies, to tell when the shop has destroyed the work.
    struct counted_capture
    {
        explicit counted_capture( std::atomic<int> & counter ) noexcept : alive{ &counter } { ++*alive; }
        counted_capture( counted_capture && other ) noexcept : alive{ other.alive } { ++*alive; }
        ~counted_capture() noexcept
        {
            std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) ); // not over at once
            --*alive;
        }
        std::atomic<int> * alive;
    }; // struct counted_capture
} // anonymous namespace

TEST( SweaterSmoke, SingleThreadedFiredWorkIsCounted )
{
    ASSERT_TRUE( psi::sweater::wait_until_idle( std::chrono::seconds( 30 ) ) );
    std::atomic<bool> done { false };
    std::atomic<int > alive{ 0     };
    psi::sweater::single_threaded::shop::fire_and_forget( [ &done, capture = counted_capture{ alive } ]() noexcept
    {
        std::this_thread::sleep_for( std::chrono::milliseconds( 50 ) );
        done.store( true, std::memory_order_release );
    } );
    EXPECT_TRUE( psi::sweater::wait_until_idle( std::chrono::seconds( 30 ) ) );
    EXPECT_TRUE( done.load( std::memory_order_acquire ) );
    EXPECT_EQ( alive.load(), 0 );
}

namespace
{
    // A shop used by the constructor of a static object, before main() and maybe
    // before the library's own static objects are initialised.
    template <typename Shop>
    unsigned spread_and_count()
    {
        Shop work_shop;
        std::atomic<unsigned> sum{ 0 };
        work_shop.spread_the_sweat( 1000, [ &sum ]( auto const begin, auto const end ) noexcept { sum += static_cast<unsigned>( end - begin ); } );
        psi::sweater::spread_chunked( work_shop, [ &sum ]( auto const begin, auto const end ) noexcept { sum += static_cast<unsigned>( end - begin ); }, 1000 );
        return sum;
    }
    // The generic pool still reads hardware_concurrency_max in its constructor.
    constexpr bool works_before_main{ !std::is_same_v<psi::sweater::shop, psi::sweater::generic::shop> };

    unsigned const spread_before_main{ spread_and_count<std::conditional_t<works_before_main, psi::sweater::shop, psi::sweater::single_threaded::shop>>() };
} // anonymous namespace

TEST( SweaterSmoke, SpreadsBeforeMain )
{
    EXPECT_EQ( spread_before_main, 2000U );
    if ( !works_before_main )
        GTEST_SKIP() << "tried with the single-threaded shop only";
}

// The caller takes part in a spread, so one completes when the pool has no thread
// left for it: here every thread is held by fired work, which waits for the end of
// the test. (More items than any pool has threads.)
TEST( SweaterSmoke, ASpreadCompletesWhileFiredWorkHoldsEveryThread )
{
    constexpr int items{ 1000 };
    psi::sweater::shop work_shop;
    std::atomic<bool> release{ false };
    std::atomic<bool> spread { false };
    std::atomic<int > sum    { 0     };
    {
        psi::sweater::test::releases_on_exit const releases{ release };
        for ( int i{ 0 }; i < items; ++i )
            ASSERT_TRUE( work_shop.fire_and_forget( [ &release ]() noexcept { release.wait( false, std::memory_order_acquire ); } ) );

        std::thread spreader
        {
            [ & ]() noexcept
            {
                work_shop.spread_the_sweat( 1000, [ &sum ]( auto const begin, auto const end ) noexcept { sum += static_cast<int>( end - begin ); } );
                spread = true;
            }
        };
        EXPECT_TRUE( psi::sweater::test::wait_for( [ &spread ] { return spread.load(); }, std::chrono::seconds( 10 ) ) );
        release = true;
        release.notify_all();
        spreader.join();
    }
    EXPECT_EQ( sum.load(), 1000 );
    EXPECT_TRUE( psi::sweater::wait_until_idle( std::chrono::seconds( 60 ) ) );
}

TEST( SweaterSmoke, SingleThreadedDispatchLiteIntoASlot )
{
    psi::sweater::single_threaded::shop work_shop;
    psi::thrd_lite::result_slot<int> number;
    for ( int value{ 0 }; value < 100; ++value )
    {
        work_shop.dispatch_lite( number, [ value ]() noexcept { return value; } );
        ASSERT_EQ( number.get(), value );
    }
    work_shop.dispatch_lite( number, []() -> int { throw std::runtime_error{ "boom" }; } );
    EXPECT_THROW( number.get(), std::runtime_error );
    EXPECT_TRUE( check_failure_to_queue( work_shop ) );
}

// On the generic pool the item of a work that fits the small buffer of a work
// item, a pointer to the slot and the work, is queued without an allocation,
// and the slot needs none either.
TEST( SweaterSmoke, DispatchLiteIntoASlotAllocatesNothing )
{
    if constexpr ( !std::is_same_v<psi::sweater::shop, psi::sweater::generic::shop> )
    {
        GTEST_SKIP() << "the operating system's pools allocate the work's closure";
    }
    else
    {
        if ( !SWEATER_TEST_COUNTS_ALLOCATIONS )
        {
            GTEST_SKIP() << "allocations are not counted under a sanitizer";
        }
        psi::sweater::shop work_shop;
        if ( work_shop.number_of_workers() < 2 )
        {
            GTEST_SKIP() << "without workers fired work runs on a thread of its own";
        }
        psi::thrd_lite::result_slot<int> number;
        for ( int value{ 0 }; value < 1'000; ++value ) // the queues get their blocks
        {
            work_shop.dispatch_lite( number, [ value ]() noexcept { return value; } );
            ASSERT_EQ( number.get(), value );
        }
        auto const before{ allocations.load( std::memory_order_relaxed ) };
        for ( int value{ 0 }; value < 10'000; ++value )
        {
            work_shop.dispatch_lite( number, [ value ]() noexcept { return value; } );
            ASSERT_EQ( number.get(), value );
        }
        EXPECT_EQ( allocations.load( std::memory_order_relaxed ) - before, 0U );
    }
}

#if PSI_SWEATER_HAS_OUTCOME
TEST( SweaterSmoke, DispatchOutcomeReturnsValue )
{
    psi::sweater::shop work_shop;
    auto future{ work_shop.dispatch_outcome( []() noexcept -> int { return 42; } ) };
    auto const result( future.get() ); // noexcept -- never throws
    ASSERT_TRUE( result.has_value() );
    EXPECT_EQ( result.value(), 42 );
}

TEST( SweaterSmoke, DispatchOutcomeCapturesException )
{
    psi::sweater::shop work_shop;
    auto future{ work_shop.dispatch_outcome( []() -> int { throw std::runtime_error{ "boom" }; } ) };
    auto const result( future.get() );
    ASSERT_TRUE( result.has_exception() );
}
#endif // PSI_SWEATER_HAS_OUTCOME

//------------------------------------------------------------------------------
// The cases below hold for any parallelism. Their point is a parallelism of
// one (a single CPU machine, affinity mask or container quota): the shop then
// has no pool threads, a spread runs on its caller and each fired item on a
// detached thread of its own, which nothing joins - the tests that fire wait
// for their fired work with wait_until_idle() before their locals go away.
// EveryCaseWithOneCpu runs this whole file that way.
//------------------------------------------------------------------------------

namespace
{
    template <typename Shop, typename Work>
    void fire( Shop & shop, Work && work ) noexcept
    {
        (void)shop.fire_and_forget( std::forward<Work>( work ) );
    }

    // Releases the work waiting for `flag` and waits for all fired work to
    // end, also on a return from a failed assertion.
    struct sets_on_exit
    {
        std::atomic<bool> & flag;
        ~sets_on_exit() noexcept
        {
            flag.store( true, std::memory_order_release );
            (void)psi::sweater::wait_until_idle( std::chrono::seconds( 30 ) );
        }
    };

    bool wait_for( std::atomic<bool> const & flag ) noexcept
    {
        return psi::sweater::test::spin_for( [ & ] { return flag.load( std::memory_order_acquire ); } );
    }
} // anonymous namespace

// Fired work is asynchronous: here it cannot finish before the fire call has
// returned, so a shop that ran it inside the call would never return.
TEST( SweaterSmoke, FiredWorkDoesNotRunInsideTheFireCall )
{
    std::atomic<bool> fire_returned{ false };
    std::atomic<bool> done         { false };
    psi::sweater::shop work_shop;
    fire( work_shop, [&]() noexcept
    {
        while ( !fire_returned.load( std::memory_order_acquire ) )
        {
            std::this_thread::yield();
        }
        done.store( true, std::memory_order_release );
    } );
    fire_returned.store( true, std::memory_order_release );
    EXPECT_TRUE( wait_for( done ) );
    EXPECT_TRUE( psi::sweater::wait_until_idle( std::chrono::seconds( 30 ) ) );
}

TEST( SweaterSmoke, SpreadCompletesWhileFiredWorkIsInFlight )
{
    std::atomic<bool> started{ false };
    std::atomic<bool> release{ false };
    std::atomic<bool> done   { false };
    std::atomic<int>  sum    { 0 };
    psi::sweater::shop work_shop;
    sets_on_exit const releases{ release };
    fire( work_shop, [&]() noexcept
    {
        started.store( true, std::memory_order_release );
        while ( !release.load( std::memory_order_acquire ) )
        {
            std::this_thread::yield();
        }
        done.store( true, std::memory_order_release );
    } );
    ASSERT_TRUE( wait_for( started ) );
    work_shop.spread_the_sweat( 1000, [&]( auto const start, auto const end ) noexcept
    {
        sum.fetch_add( static_cast<int>( end - start ), std::memory_order_relaxed );
    } );
    EXPECT_EQ( sum.load(), 1000 );
    release.store( true, std::memory_order_release );
    EXPECT_TRUE( wait_for( done ) );
}

TEST( SweaterSmoke, FiredWorkCanSpreadAndFire )
{
    std::atomic<bool> done{ false };
    std::atomic<int>  sum { 0 };
    psi::sweater::shop work_shop;
    fire( work_shop, [&]() noexcept
    {
        work_shop.spread_the_sweat( 1000, [&]( auto const start, auto const end ) noexcept
        {
            sum.fetch_add( static_cast<int>( end - start ), std::memory_order_relaxed );
        } );
        fire( work_shop, [&]() noexcept { done.store( true, std::memory_order_release ); } );
    } );
    EXPECT_TRUE( wait_for( done ) );
    EXPECT_TRUE( psi::sweater::wait_until_idle( std::chrono::seconds( 30 ) ) );
    EXPECT_EQ( sum.load(), 1000 );
}

#ifdef __linux__ // the pool-of-threads implementation
// With a parallelism of one a spread is plain serial code on its caller: no
// pool thread takes part in it, whether or not the shop holds fired work.
TEST( SweaterSmoke, AParallelismOfOneSpreadsOnTheCaller )
{
    psi::sweater::shop work_shop;
    if ( psi::sweater::test::restricted_cpus() == 1 )
    {
        ASSERT_EQ( static_cast<int>( psi::thrd_lite::hardware_concurrency_max ), 1 );
    }
    else
    {
        work_shop.set_max_allowed_threads( 1 );
    }
    EXPECT_EQ( work_shop.number_of_workers(), 1 );

    auto const caller{ std::this_thread::get_id() };
    std::atomic<int> sum        { 0 };
    std::atomic<int> off_caller { 0 };
    auto const spread
    {
        [&]
        {
            work_shop.spread_the_sweat( 1000, [&]( auto const start, auto const end ) noexcept
            {
                if ( std::this_thread::get_id() != caller )
                    off_caller.fetch_add( 1, std::memory_order_relaxed );
                sum.fetch_add( static_cast<int>( end - start ), std::memory_order_relaxed );
            } );
        }
    };
    spread();

    std::atomic<bool> started{ false };
    std::atomic<bool> release{ false };
    std::atomic<bool> done   { false };
    sets_on_exit const releases{ release };
    fire( work_shop, [&]() noexcept
    {
        started.store( true, std::memory_order_release );
        while ( !release.load( std::memory_order_acquire ) )
        {
            std::this_thread::yield();
        }
        done.store( true, std::memory_order_release );
    } );
    ASSERT_TRUE( wait_for( started ) );
    spread();
    release.store( true, std::memory_order_release );
    EXPECT_TRUE( wait_for( done ) );

    EXPECT_EQ( sum.load(), 2000 );
    EXPECT_EQ( off_caller.load(), 0 );

    auto future{ work_shop.dispatch( []() noexcept -> int { return 42; } ) };
    EXPECT_EQ( future.get(), 42 );

    // There is no pool thread to bind.
    EXPECT_FALSE( work_shop.bind_worker_to_cpu( 0, static_cast<unsigned>( ::sched_getcpu() ) ) );
    EXPECT_TRUE( psi::sweater::wait_until_idle( std::chrono::seconds( 30 ) ) );
}

// A thread that cannot be created is a failed fire: reported as one, the work
// neither run nor leaked, and the shop usable afterwards.
TEST( SweaterSmoke, AParallelismOfOneReportsAThreadItCannotCreate )
{
    ::rlimit original;
    ASSERT_EQ( ::getrlimit( RLIMIT_NPROC, &original ), 0 );
    struct restores_limit
    {
        ::rlimit const & limit;
        ~restores_limit() noexcept { ::setrlimit( RLIMIT_NPROC, &limit ); }
    };

    struct counted
    {
        counted( std::atomic<int> & counter ) noexcept : alive{ &counter } { counter.fetch_add( 1 ); }
        counted( counted && other ) noexcept : alive{ std::exchange( other.alive, nullptr ) } {}
        ~counted() noexcept { if ( alive ) alive->fetch_sub( 1 ); }
        std::atomic<int> * alive;
    };
    std::atomic<int> captures_alive{ 0 };
    std::atomic<int> runs          { 0 };

    psi::sweater::shop work_shop;
    work_shop.set_max_allowed_threads( 1 );
    {
        restores_limit const restore{ original };
        // No more threads for this user (the limit counts those of all its
        // processes; it does not apply to a privileged process).
        ::rlimit const none{ .rlim_cur = 1, .rlim_max = original.rlim_max };
        ASSERT_EQ( ::setrlimit( RLIMIT_NPROC, &none ), 0 );
        {
            pthread_t probe;
            if ( ::pthread_create( &probe, nullptr, []( void * ) -> void * { return nullptr; }, nullptr ) == 0 )
            {
                ::pthread_join( probe, nullptr );
                GTEST_SKIP() << "the thread limit does not apply to this process";
            }
        }

        EXPECT_FALSE( work_shop.fire_and_forget( [ &runs, capture = counted{ captures_alive } ]() noexcept { runs.fetch_add( 1 ); } ) );
        EXPECT_EQ( captures_alive.load(), 0 );

        auto future{ work_shop.dispatch( [ &runs, capture = counted{ captures_alive } ]() noexcept -> int { runs.fetch_add( 1 ); return 1; } ) };
        EXPECT_THROW( future.get(), std::bad_alloc );
        auto lite_future{ work_shop.dispatch_lite( [ &runs, capture = counted{ captures_alive } ]() noexcept -> int { runs.fetch_add( 1 ); return 1; } ) };
        EXPECT_THROW( lite_future.get(), std::bad_alloc );
        EXPECT_EQ( captures_alive.load(), 0 );
    }
    EXPECT_EQ( runs.load(), 0 );
    EXPECT_TRUE( psi::sweater::wait_until_idle( std::chrono::seconds( 30 ) ) );

    auto after{ work_shop.dispatch( []() noexcept -> int { return 43; } ) };
    EXPECT_EQ( after.get(), 43 );
}
#endif // __linux__

#if defined( __linux__ ) && PSI_SWEATER_EXACT_WORKER_SELECTION
namespace
{
    // The ids of the threads of this process.
    std::set<pid_t> process_threads()
    {
        std::set<pid_t> ids;
        for ( auto const & entry : std::filesystem::directory_iterator{ "/proc/self/task" } )
            ids.insert( static_cast<pid_t>( std::stol( entry.path().filename().string() ) ) );
        return ids;
    }

    // Calls set_up( shop ) on a shop that was constructed just now, whose workers
    // may not have started yet, and then check( id ) for the thread of each worker.
    template <typename SetUp, typename Check>
    void for_every_worker_of_new_shops( SetUp const & set_up, Check const & check )
    {
        for ( auto round{ 0 }; round < 10; ++round )
        {
            auto const others{ process_threads() };
            psi::sweater::shop work_shop;
            set_up( work_shop );
            auto workers{ 0U };
            for ( auto const id : process_threads() )
            {
                if ( others.contains( id ) )
                    continue;
                ++workers;
                check( id );
            }
            EXPECT_EQ( workers, psi::sweater::test::worker_threads( work_shop ) );
        }
    }
} // anonymous namespace

// Every worker gets the priority, and the calling thread keeps its own.
TEST( SweaterSmoke, SetPriorityReachesEveryWorker )
{
    using psi::thrd_lite::priority;

    auto const callers_nice{ ::getpriority( PRIO_PROCESS, 0 ) };
    for_every_worker_of_new_shops
    (
        // the lowest priority: no thread needs a privilege to get it
        []( psi::sweater::shop & work_shop ) { EXPECT_TRUE( work_shop.set_priority( priority::idle ) ); },
        []( pid_t const worker ) { EXPECT_EQ( ::getpriority( PRIO_PROCESS, static_cast<id_t>( worker ) ), static_cast<int>( priority::idle ) ); }
    );
    EXPECT_EQ( ::getpriority( PRIO_PROCESS, 0 ), callers_nice );
}

// Every worker is bound to the CPU, and the calling thread is not.
TEST( SweaterSmoke, BindWorkerBindsTheWorkerAndNotTheCaller )
{
    auto const cpus{ psi::sweater::test::allowed_cpus() };
    ASSERT_FALSE( cpus.empty() );
    for_every_worker_of_new_shops
    (
        [ & ]( psi::sweater::shop & work_shop )
        {
            for ( auto worker{ 0U }; worker < psi::sweater::test::worker_threads( work_shop ); ++worker )
                EXPECT_TRUE( work_shop.bind_worker_to_cpu( static_cast<psi::thrd_lite::hardware_concurrency_t>( worker ), static_cast<unsigned>( cpus.front() ) ) );
        },
        [ & ]( pid_t const worker )
        {
            cpu_set_t mask;
            CPU_ZERO( &mask );
            EXPECT_EQ( ::sched_getaffinity( worker, sizeof( mask ), &mask ), 0 );
            EXPECT_EQ( CPU_COUNT( &mask ), 1 );
            EXPECT_TRUE( CPU_ISSET( cpus.front(), &mask ) );
        }
    );
    EXPECT_EQ( psi::sweater::test::allowed_cpus(), cpus );
}
#endif // Linux with exact worker selection

SWEATER_TEST_EVERY_CASE_WITH_ONE_CPU( SweaterSmoke )
