////////////////////////////////////////////////////////////////////////////////
/// Long tasks (long_task.hpp): work that may block, started next to the
/// compute work of a shop. The tests run against the implementation the build
/// selects (the Windows thread pool, GCD or the generic pool), and, built a
/// second and a third time, against the single_threaded and the libuv shops
/// (SWEATER_LONG_TASK_TEST_SINGLE_THREADED, SWEATER_LONG_TASK_TEST_LIBUV).
///
/// The allocation of a task is counted through the replaced aligned operator
/// new and delete below: the work of the counted tests is aligned to
/// counted_alignment, which nothing else in the process uses, so every
/// allocation with that alignment is the allocation of a task.
///
/// The build of the library's own implementation also loads a module
/// (long_task_module.cpp, at SWEATER_LONG_TASK_TEST_MODULE) that starts a task,
/// and starts copies of itself that exit with such a task still running.
////////////////////////////////////////////////////////////////////////////////
#if defined( SWEATER_LONG_TASK_TEST_SINGLE_THREADED )
#   include <psi/sweater/impls/single_threaded.hpp>
using test_shop = psi::sweater::single_threaded::shop;
#elif defined( SWEATER_LONG_TASK_TEST_LIBUV )
#   include <psi/sweater/impls/libuv.hpp>
using test_shop = psi::sweater::libuv::shop;
#else
#   include <psi/sweater/sweater.hpp>
using test_shop = psi::sweater::shop;
#   define SWEATER_LONG_TASK_TEST_LIBRARY_SHOP
#endif

#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string_view>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#   include <malloc.h>
#   ifndef WIN32_LEAN_AND_MEAN
#       define WIN32_LEAN_AND_MEAN
#   endif
#   include <windows.h>
#else
#   include <dlfcn.h>
#   include <signal.h>
#   include <spawn.h>
#   include <sys/wait.h>
extern char ** environ;
#endif
//------------------------------------------------------------------------------

namespace
{
    constexpr std::size_t counted_alignment{ 512 };

    std::atomic<int> counted_allocations{ 0 }; // allocated and not yet freed

    void * allocate_aligned( std::size_t const size, std::align_val_t const alignment ) noexcept
    {
        auto const align{ std::max( static_cast<std::size_t>( alignment ), sizeof( void * ) ) };
        auto const bytes{ std::max<std::size_t>( size, 1 ) };
#   ifdef _WIN32
        void * const p{ ::_aligned_malloc( bytes, align ) };
#   else
        void * p{ nullptr };
        if ( ::posix_memalign( &p, align, bytes ) != 0 )
            p = nullptr;
#   endif
        if ( p && ( static_cast<std::size_t>( alignment ) == counted_alignment ) )
            counted_allocations.fetch_add( 1, std::memory_order_relaxed );
        return p;
    }

    void free_aligned( void * const p, std::align_val_t const alignment ) noexcept
    {
        if ( !p )
            return;
        if ( static_cast<std::size_t>( alignment ) == counted_alignment )
            counted_allocations.fetch_sub( 1, std::memory_order_relaxed );
#   ifdef _WIN32
        ::_aligned_free( p );
#   else
        std::free( p );
#   endif
    }

    void * allocate_aligned_or_throw( std::size_t const size, std::align_val_t const alignment )
    {
        if ( auto * const p{ allocate_aligned( size, alignment ) } )
            return p;
        throw std::bad_alloc{};
    }
} // anonymous namespace

// The replaced aligned allocation functions (all of them, so that every
// aligned allocation and deallocation in the process goes through the same
// allocator).
void * operator new  ( std::size_t const size, std::align_val_t const alignment )                          { return allocate_aligned_or_throw( size, alignment ); }
void * operator new[]( std::size_t const size, std::align_val_t const alignment )                          { return allocate_aligned_or_throw( size, alignment ); }
void * operator new  ( std::size_t const size, std::align_val_t const alignment, std::nothrow_t const & ) noexcept { return allocate_aligned( size, alignment ); }
void * operator new[]( std::size_t const size, std::align_val_t const alignment, std::nothrow_t const & ) noexcept { return allocate_aligned( size, alignment ); }
void operator delete  ( void * const p, std::align_val_t const alignment ) noexcept { free_aligned( p, alignment ); }
void operator delete[]( void * const p, std::align_val_t const alignment ) noexcept { free_aligned( p, alignment ); }
void operator delete  ( void * const p, std::size_t, std::align_val_t const alignment ) noexcept { free_aligned( p, alignment ); }
void operator delete[]( void * const p, std::size_t, std::align_val_t const alignment ) noexcept { free_aligned( p, alignment ); }
void operator delete  ( void * const p, std::align_val_t const alignment, std::nothrow_t const & ) noexcept { free_aligned( p, alignment ); }
void operator delete[]( void * const p, std::align_val_t const alignment, std::nothrow_t const & ) noexcept { free_aligned( p, alignment ); }

//------------------------------------------------------------------------------

namespace
{
    using namespace std::chrono_literals;

    // Long enough for a loaded CI machine, short enough to fail a hang in
    // minutes rather than at the timeout of ctest.
    constexpr auto patience{ 60s };

    // The handle of a started task. A start that fails throws.
    template <typename F>
    psi::sweater::long_task start_task( F && work )
    {
        return *test_shop::start_long_task( std::forward<F>( work ) );
    }

    template <typename Predicate>
    bool eventually( Predicate && predicate )
    {
        auto const deadline{ std::chrono::steady_clock::now() + patience };
        while ( !predicate() )
        {
            if ( std::chrono::steady_clock::now() >= deadline )
                return false;
            std::this_thread::sleep_for( 1ms );
        }
        return true;
    }

    // Work that blocks until it is asked to stop: it registers a stop callback
    // that wakes it, as blocking work does with its own waker.
    struct blocks_until_stopped
    {
        std::atomic<int> * p_started;
        std::atomic<int> * p_ended;

        void operator()( std::stop_token const token ) const noexcept
        {
            std::atomic<bool> stop{ false };
            std::stop_callback const wake{ token, [ &stop ]() noexcept { stop.store( true ); stop.notify_all(); } };
            p_started->fetch_add( 1 );
            stop.wait( false );
            p_ended->fetch_add( 1 );
        }
    }; // struct blocks_until_stopped

    // Work aligned so that its task's allocation is counted.
    struct alignas( counted_alignment ) counted_work
    {
        std::atomic<bool> * p_ran;

        void operator()( std::stop_token ) const noexcept { p_ran->store( true ); }
    }; // struct counted_work

    // Work whose function object takes a while to be destroyed, and says when
    // it has been.
    class slow_to_destroy
    {
    public:
        explicit slow_to_destroy( std::atomic<bool> & destroyed ) noexcept : p_destroyed_{ &destroyed } {}
        slow_to_destroy( slow_to_destroy && other ) noexcept : p_destroyed_{ std::exchange( other.p_destroyed_, nullptr ) } {}
        ~slow_to_destroy() noexcept
        {
            if ( p_destroyed_ ) // not a moved from one
            {
                std::this_thread::sleep_for( 50ms );
                p_destroyed_->store( true );
            }
        }

        void operator()() const noexcept {}

    private:
        std::atomic<bool> * p_destroyed_;
    }; // class slow_to_destroy
} // anonymous namespace

// start_long_task() is static on every implementation, so the same call
// compiles wherever the code is built.
TEST( LongTask, RunsOnAnotherThreadAndWaitReturnsAfterItsEnd )
{
    std::atomic<bool>            ran{ false };
    std::atomic<std::thread::id> runner{};
    auto task{ start_task( [ & ]() noexcept
    {
        runner.store( std::this_thread::get_id() );
        std::this_thread::sleep_for( 50ms );
        ran.store( true );
    } ) };
    ASSERT_TRUE( task );
    task.wait();
    EXPECT_TRUE ( ran.load() );
    EXPECT_NE   ( runner.load(), std::this_thread::get_id() );
    EXPECT_FALSE( task ); // wait() leaves the handle empty
    EXPECT_TRUE ( task.finished() );
    task.wait(); // nothing more to wait for
}

TEST( LongTask, StopRequestReachesTheWork )
{
    std::atomic<bool> running{ false };
    auto task{ start_task( [ & ]( std::stop_token const token ) noexcept
    {
        running.store( true );
        while ( !token.stop_requested() )
            std::this_thread::sleep_for( 1ms );
    } ) };
    ASSERT_TRUE( task );
    ASSERT_TRUE( eventually( [ & ] { return running.load(); } ) );
    std::this_thread::sleep_for( 20ms );
    EXPECT_FALSE( task.finished() ); // it runs until asked to stop
    EXPECT_FALSE( task.get_stop_token().stop_requested() );

    EXPECT_TRUE ( task.request_stop() );
    EXPECT_FALSE( task.request_stop() ); // the request was made already
    EXPECT_TRUE ( task.get_stop_token().stop_requested() );
    EXPECT_TRUE ( eventually( [ & ] { return task.finished(); } ) );
    task.wait();
    EXPECT_TRUE ( task.get_stop_token().stop_requested() ); // the stop state stays with the handle
    EXPECT_FALSE( task.request_stop() );
}

TEST( LongTask, StopCallbackWakesBlockedWork )
{
    std::atomic<int> started{ 0 };
    std::atomic<int> ended  { 0 };
    auto task{ start_task( blocks_until_stopped{ &started, &ended } ) };
    ASSERT_TRUE( task );
    ASSERT_TRUE( eventually( [ & ] { return started.load() == 1; } ) );
    std::this_thread::sleep_for( 20ms );
    EXPECT_EQ( ended.load(), 0 );
    task.request_stop();
    task.wait();
    EXPECT_EQ( ended.load(), 1 );
}

// Another thread asks the task to stop while its owner waits for it, and goes
// on using the handle's stop token after the wait returned: the stop state is
// the handle's own, so the wait does not take it away.
TEST( LongTask, StopRequestFromAnotherThreadWhileTheOwnerWaits )
{
    for ( int round{ 0 }; round < 100; ++round )
    {
        std::atomic<int>  started{ 0 }, ended{ 0 };
        std::atomic<bool> owner_returned{ false };
        std::atomic<int>  tokens_not_stopped{ 0 };
        auto task{ start_task( blocks_until_stopped{ &started, &ended } ) };
        ASSERT_TRUE( task );
        ASSERT_TRUE( eventually( [ & ] { return started.load() == 1; } ) );
        std::thread stopper{ [ & ]() noexcept
        {
            do
            {
                task.request_stop();
                if ( !task.get_stop_token().stop_requested() )
                    tokens_not_stopped.fetch_add( 1 );
            } while ( !owner_returned.load() );
            if ( !task.get_stop_token().stop_requested() )
                tokens_not_stopped.fetch_add( 1 );
        } };
        task.wait();
        owner_returned.store( true );
        stopper.join();
        ASSERT_EQ( ended.load(), 1 );
        ASSERT_EQ( tokens_not_stopped.load(), 0 ) << "in round " << round;
    }
}

TEST( LongTask, DestructorStopsAndWaits )
{
    std::atomic<bool> stopped_and_ended{ false };
    {
        auto task{ start_task( [ & ]( std::stop_token const token ) noexcept
        {
            while ( !token.stop_requested() )
                std::this_thread::sleep_for( 1ms );
            std::this_thread::sleep_for( 50ms ); // the destructor waits for this too
            stopped_and_ended.store( true );
        } ) };
        ASSERT_TRUE( task );
    }
    EXPECT_TRUE( stopped_and_ended.load() );
}

TEST( LongTask, WaitReturnsOnlyOnceTheWorkIsDestroyed )
{
    std::atomic<bool> destroyed{ false };
    auto task{ start_task( slow_to_destroy{ destroyed } ) };
    ASSERT_TRUE( task );
    task.wait();
    EXPECT_TRUE( destroyed.load() );
}

#ifdef SWEATER_LONG_TASK_TEST_THREAD_PER_TASK
// Where a task has a thread of its own, the wait joins that thread: it returns
// only once the thread has exited, after the destructors of its thread_local
// objects, which run after the last of the task's code.
namespace
{
    std::atomic<bool> thread_exit_done{ false };

    struct slow_at_thread_exit
    {
        bool armed{ false };
        ~slow_at_thread_exit() noexcept
        {
            if ( armed )
            {
                std::this_thread::sleep_for( 50ms );
                thread_exit_done.store( true );
            }
        }
    }; // struct slow_at_thread_exit

    thread_local slow_at_thread_exit at_thread_exit;
} // anonymous namespace

TEST( LongTask, WaitReturnsOnlyOnceTheThreadHasExited )
{
    thread_exit_done.store( false );
    auto task{ start_task( []() noexcept { at_thread_exit.armed = true; } ) };
    ASSERT_TRUE( task );
    task.wait();
    EXPECT_TRUE( thread_exit_done.load() );
}
#endif // SWEATER_LONG_TASK_TEST_THREAD_PER_TASK

TEST( LongTask, MoveAssignmentEndsTheTaskItReplaces )
{
    std::atomic<int> first_started{ 0 }, first_ended{ 0 }, second_started{ 0 }, second_ended{ 0 };
    auto task{ start_task( blocks_until_stopped{ &first_started, &first_ended } ) };
    ASSERT_TRUE( task );
    ASSERT_TRUE( eventually( [ & ] { return first_started.load() == 1; } ) );

    task = start_task( blocks_until_stopped{ &second_started, &second_ended } );
    EXPECT_EQ( first_ended.load(), 1 ); // stopped and waited for by the assignment
    ASSERT_TRUE( task );
    ASSERT_TRUE( eventually( [ & ] { return second_started.load() == 1; } ) );
    EXPECT_EQ   ( second_ended.load(), 0 );
    EXPECT_FALSE( task.get_stop_token().stop_requested() ); // the stop state of the second task

    auto moved{ std::move( task ) };
    EXPECT_FALSE( task );
    EXPECT_FALSE( task.get_stop_token().stop_possible() ); // the stop state moved too
    EXPECT_TRUE ( moved );
    EXPECT_FALSE( moved.finished() );
    moved.request_stop();
    moved.wait();
    EXPECT_EQ( second_ended.load(), 1 );
}

#ifdef SWEATER_LONG_TASK_TEST_LIBRARY_SHOP
namespace
{
    // Starts `count` blocking tasks, checks that all of them run at once and
    // that short work, dispatched work and a spread still run meanwhile, then
    // ends the tasks.
    void blocking_tasks_beside_short_work( test_shop & shop, int const count )
    {
        std::atomic<int> started{ 0 };
        std::atomic<int> ended  { 0 };
        std::vector<psi::sweater::long_task> tasks;
        for ( int i{ 0 }; i < count; ++i )
        {
            tasks.push_back( start_task( blocks_until_stopped{ &started, &ended } ) );
            ASSERT_TRUE( tasks.back() );
        }
        ASSERT_TRUE( eventually( [ & ] { return started.load() == count; } ) ) << started.load() << " of " << count << " started";

        std::atomic<bool> fired{ false };
        shop.fire_and_forget( [ &fired ]() noexcept { fired.store( true ); } );
        EXPECT_TRUE( eventually( [ & ] { return fired.load(); } ) );

        auto future{ shop.dispatch_lite( []() noexcept { return 42; } ) };
        EXPECT_EQ( future.get(), 42 );

        std::atomic<std::uint32_t> iterations{ 0 };
        shop.spread_the_sweat( 1000, [ &iterations ]( auto const start, auto const end ) noexcept { iterations.fetch_add( end - start ); } );
        EXPECT_EQ( iterations.load(), 1000U );

        EXPECT_EQ( ended.load(), 0 );
        tasks.clear(); // each handle stops its task and waits for it
        EXPECT_EQ( ended.load(), count );
        EXPECT_TRUE( psi::sweater::wait_until_idle( patience ) );
    }
} // anonymous namespace

// Many more blocking tasks than the shop has workers.
TEST( LongTask, BlockingTasksLeaveTheComputeWorkersFree )
{
    test_shop shop;
    blocking_tasks_beside_short_work( shop, 2 * static_cast<int>( shop.number_of_workers() ) + 2 );
}

// Hundreds of blocking tasks. Where each task has a thread of its own, 1000 of
// them. The Windows thread pool and GCD have a limit on threads for the whole
// process, which the long tasks share with the short work and the spreads (500
// threads by the Windows documentation, 512 on macOS by default, see
// docs/long-tasks.md): there the test stays well below it, with 256 tasks.
TEST( LongTask, HundredsOfBlockingTasks )
{
#ifdef SWEATER_LONG_TASK_TEST_THREAD_PER_TASK
    constexpr int count{ 1000 };
#else
    constexpr int count{ 256 };
#endif
    test_shop shop;
    blocking_tasks_beside_short_work( shop, count );
}

namespace
{
    // Work that blocks on an object that all the tasks share: one flag, set
    // by the first stop request.
    struct blocks_on_a_shared_flag
    {
        std::atomic<bool> * p_flag;
        std::atomic<int>  * p_started;

        void operator()( std::stop_token const token ) const noexcept
        {
            std::stop_callback const wake{ token, [ p_flag = p_flag ]() noexcept { p_flag->store( true ); p_flag->notify_all(); } };
            p_started->fetch_add( 1 );
            p_flag->wait( false );
        }
    }; // struct blocks_on_a_shared_flag
} // anonymous namespace

// Tasks that all block on one shared object start within seconds. The default
// pool of Windows adds threads for callbacks that block on a shared object
// only a few per second (it had about 70 of these 256 running after 10 s),
// unless the callbacks are marked as running long, which the windows shop
// does (see docs/long-tasks.md). With the mark, or with a thread per task,
// they all start within milliseconds.
TEST( LongTask, TasksBlockedOnOneSharedObjectStartPromptly )
{
    constexpr int  count   { 256 };
    constexpr auto promptly{ 10s };
    std::atomic<bool> flag   { false };
    std::atomic<int>  started{ 0 };
    std::vector<psi::sweater::long_task> tasks;
    for ( int i{ 0 }; i < count; ++i )
    {
        tasks.push_back( start_task( blocks_on_a_shared_flag{ &flag, &started } ) );
        ASSERT_TRUE( tasks.back() );
    }
    auto const deadline{ std::chrono::steady_clock::now() + promptly };
    while ( ( started.load() < count ) && ( std::chrono::steady_clock::now() < deadline ) )
        std::this_thread::sleep_for( 1ms );
    EXPECT_EQ( started.load(), count ) << "the tasks did not all start within " << promptly.count() << " s";
    tasks.clear(); // the first stop request releases them all
}

// A long task is not short fire_and_forget work: it does not keep
// wait_until_idle() from returning.
TEST( LongTask, IsNotCountedAsWorkInFlight )
{
    std::atomic<int> started{ 0 }, ended{ 0 };
    auto task{ start_task( blocks_until_stopped{ &started, &ended } ) };
    ASSERT_TRUE( task );
    ASSERT_TRUE( eventually( [ & ] { return started.load() == 1; } ) );
    EXPECT_TRUE( psi::sweater::wait_until_idle( patience ) );
    EXPECT_EQ( psi::sweater::in_flight_count(), 0U );
}
#endif // SWEATER_LONG_TASK_TEST_LIBRARY_SHOP

TEST( LongTask, WorkThatTakesNoStopToken )
{
    std::atomic<bool> ran{ false };
    auto task{ start_task( [ &ran ]() noexcept { ran.store( true ); } ) };
    ASSERT_TRUE( task );
    task.wait();
    EXPECT_TRUE( ran.load() );
}

TEST( LongTask, NothingIsLeftBehind )
{
    ASSERT_EQ( counted_allocations.load(), 0 );

    std::atomic<bool> ran{ false };
    {
        auto task{ start_task( counted_work{ &ran } ) };
        ASSERT_TRUE( task );
        EXPECT_EQ( counted_allocations.load(), 1 ); // the state, the runner and the work: one allocation
        task.wait();
        EXPECT_TRUE( ran.load() );
        EXPECT_EQ( counted_allocations.load(), 0 ); // freed by the wait
    }

    ran.store( false );
    {
        auto task{ start_task( counted_work{ &ran } ) };
        ASSERT_TRUE( task );
        ASSERT_TRUE( eventually( [ & ] { return task.finished(); } ) );
        EXPECT_EQ( counted_allocations.load(), 1 ); // the task has ended, but its handle has not waited yet
    } // the destructor waits, then frees
    EXPECT_TRUE( ran.load() );
    EXPECT_EQ( counted_allocations.load(), 0 );
}

namespace
{
    // The part of a shop's implementation that runs a task, refusing to.
    // The error it refuses with is the platform's own for "no thread".
#ifdef _WIN32
    constexpr auto refusal_code{ static_cast<psi::sweater::os_error::value_type>( ERROR_NOT_ENOUGH_MEMORY ) };
#else
    constexpr auto refusal_code{ static_cast<psi::sweater::os_error::value_type>( EAGAIN ) };
#endif

    struct refusing_runner
    {
        [[ nodiscard ]] static psi::sweater::os_error start( psi::sweater::detail::long_task_state & ) noexcept { return psi::sweater::os_error{ refusal_code }; }
        [[ nodiscard ]] static bool join() noexcept { return true; }
    }; // struct refusing_runner
} // anonymous namespace

TEST( LongTask, AFailedStartDestroysTheWorkWithoutRunningIt )
{
    std::atomic<bool> ran      { false };
    std::atomic<bool> destroyed{ false };
    struct work_that_must_not_run
    {
        counted_work    counted;
        slow_to_destroy destroy;
        void operator()( std::stop_token const token ) noexcept { counted( token ); }
    };
    auto result{ psi::sweater::detail::start_long_task<refusing_runner>( work_that_must_not_run{ counted_work{ &ran }, slow_to_destroy{ destroyed } } ) };
    auto const checked{ std::move( result ).as_result_or_error() }; // inspected: it does not throw
    ASSERT_FALSE( checked.succeeded() );
    EXPECT_EQ( checked.error().value, refusal_code ); // the system's error, passed through unchanged
    EXPECT_FALSE( ran.load() );
    EXPECT_TRUE ( destroyed.load() );
    EXPECT_EQ   ( counted_allocations.load(), 0 );
}

// A failed start that is not checked throws when the handle is taken from it.
TEST( LongTask, AFailedStartThrowsWhenItIsNotChecked )
{
    std::atomic<bool> ran      { false };
    std::atomic<bool> destroyed{ false };
    struct work_that_must_not_run
    {
        counted_work    counted;
        slow_to_destroy destroy;
        void operator()( std::stop_token const token ) noexcept { counted( token ); }
    };
    try
    {
        auto task{ *psi::sweater::detail::start_long_task<refusing_runner>( work_that_must_not_run{ counted_work{ &ran }, slow_to_destroy{ destroyed } } ) };
        FAIL() << "the failed start did not throw";
    }
    catch ( std::system_error const & error )
    {
        // psi::err's exception carries the system's own error code and text
        EXPECT_EQ   ( error.code().value(), static_cast<int>( refusal_code ) );
        EXPECT_FALSE( std::string_view{ error.what() }.empty() );
#   ifndef _WIN32
        EXPECT_EQ( std::string_view{ error.what() }, std::string_view{ std::strerror( refusal_code ) } );
#   endif
    }
    EXPECT_FALSE( ran.load() );
    EXPECT_TRUE ( destroyed.load() );
    EXPECT_EQ   ( counted_allocations.load(), 0 );
}

TEST( LongTask, AnAllocationThatFailsIsReportedWithTheSystemsOutOfMemoryCode )
{
#ifdef _WIN32
    EXPECT_EQ( psi::sweater::detail::out_of_memory().value, static_cast<psi::sweater::os_error::value_type>( ERROR_NOT_ENOUGH_MEMORY ) );
#else
    EXPECT_EQ( psi::sweater::detail::out_of_memory().value, static_cast<psi::sweater::os_error::value_type>( ENOMEM ) );
#endif
}

// Tasks that end at once, waited for at once or dropped at once.
TEST( LongTask, ManyShortTasks )
{
    std::atomic<int>  runs{ 0 };
    std::atomic<bool> ran { false };
    constexpr int count{ 500 };
    for ( int i{ 0 }; i < count; ++i )
    {
        auto task{ start_task( [ &runs ]() noexcept { runs.fetch_add( 1 ); } ) };
        ASSERT_TRUE( task );
        if ( i % 2 )
            task.wait();
        auto counted{ start_task( counted_work{ &ran } ) };
        ASSERT_TRUE( counted );
    }
    EXPECT_EQ( runs.load(), count );
    EXPECT_EQ( counted_allocations.load(), 0 );
}

TEST( LongTask, StartedFromALongTask )
{
    std::atomic<bool> inner_ran{ false };
    auto outer{ start_task( [ & ]() noexcept
    {
        auto inner{ start_task( [ & ]() noexcept { inner_ran.store( true ); } ) };
        if ( inner )
            inner.wait();
    } ) };
    ASSERT_TRUE( outer );
    outer.wait();
    EXPECT_TRUE( inner_ran.load() );
}

// A task's work that ends its own task (here, by destroying its handle) would
// wait for itself for ever: it terminates the process instead.
TEST( LongTaskDeathTest, WorkThatWaitsForItsOwnTaskTerminates )
{
    GTEST_FLAG_SET( death_test_style, "threadsafe" );
    EXPECT_DEATH(
    {
        std::atomic<bool>                       handle_stored{ false };
        std::optional<psi::sweater::long_task> task;
        task.emplace( start_task( [ & ]() noexcept
        {
            handle_stored.wait( false );
            task.reset();
        } ) );
        handle_stored.store( true );
        handle_stored.notify_all();
        std::this_thread::sleep_for( patience );
        std::_Exit( 0 ); // not terminated: the task hangs, and must not be waited for here
    }, "" );
}

TEST( LongTask, AnEmptyHandle )
{
    psi::sweater::long_task task;
    EXPECT_FALSE( task );
    EXPECT_TRUE ( task.finished() );
    EXPECT_FALSE( task.request_stop() );
    EXPECT_FALSE( task.get_stop_token().stop_possible() );
    task.wait(); // nothing to wait for
    task.wait();
    EXPECT_FALSE( task );

    auto started{ start_task( []() noexcept {} ) };
    ASSERT_TRUE( started );
    auto moved{ std::move( started ) };
    started.wait(); // moved from: nothing to wait for
    moved.wait();
    moved.wait();   // waited for already
    EXPECT_FALSE( moved );
}

#ifdef SWEATER_LONG_TASK_TEST_MODULE
namespace
{
    // The path of the test module (CMake writes it with forward slashes,
    // which the Windows loader does not take in every call).
    std::string const & module_path()
    {
        static std::string const path{ []
        {
            std::string path{ SWEATER_LONG_TASK_TEST_MODULE };
#       ifdef _WIN32
            std::replace( path.begin(), path.end(), '/', '\\' );
#       endif
            return path;
        }() };
        return path;
    }

    // The test module (long_task_module.cpp), loaded for the scope.
    class test_module
    {
    public:
        test_module() noexcept
#   ifdef _WIN32
            : handle_{ ::LoadLibraryA( module_path().c_str() ) } {}
       ~test_module() noexcept { if ( handle_ ) ::FreeLibrary( handle_ ); }
#   else
            : handle_{ ::dlopen( module_path().c_str(), RTLD_NOW | RTLD_LOCAL ) } {}
       ~test_module() noexcept { if ( handle_ ) ::dlclose( handle_ ); }
#   endif
        test_module( test_module const & ) = delete;
        test_module & operator=( test_module const & ) = delete;

        explicit operator bool() const noexcept { return handle_ != nullptr; }

        bool start() const noexcept { return function<bool () noexcept>( "sweater_long_task_module_start" )(); }
        void stop () const noexcept {        function<void () noexcept>( "sweater_long_task_module_stop"  )(); }

        // Leaves the module loaded until the process exits.
        void keep() noexcept { handle_ = nullptr; }

        static bool loaded() noexcept
        {
#       ifdef _WIN32
            return ::GetModuleHandleA( module_path().c_str() ) != nullptr;
#       else
            auto * const handle{ ::dlopen( module_path().c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD ) };
            if ( handle )
                ::dlclose( handle );
            return handle != nullptr;
#       endif
        }

    private:
        template <typename Function>
        Function & function( char const * const name ) const noexcept
        {
#       ifdef _WIN32
            auto const address{ ::GetProcAddress( handle_, name ) };
#       else
            auto const address{ ::dlsym( handle_, name ) };
#       endif
            if ( !address )
                std::abort();
            return *reinterpret_cast<Function *>( address );
        }

#   ifdef _WIN32
        HMODULE handle_;
#   else
        void *  handle_;
#   endif
    }; // class test_module

    char const * self_path{ nullptr };

    // A copy of this executable that runs exit_with_a_task_in_a_module().
    class child_process
    {
    public:
        explicit child_process( char const * const argument )
        {
#       ifdef _WIN32
            char path[ MAX_PATH ];
            ::GetModuleFileNameA( nullptr, path, MAX_PATH );
            std::string command_line{ std::string{ '"' } + path + "\" " + argument };
            STARTUPINFOA        startup{ .cb = sizeof( STARTUPINFOA ) };
            PROCESS_INFORMATION process;
            if ( !::CreateProcessA( path, command_line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process ) )
                std::abort();
            ::CloseHandle( process.hThread );
            process_ = process.hProcess;
#       else
            std::string arguments[]{ self_path, argument };
            char * argv[]{ arguments[ 0 ].data(), arguments[ 1 ].data(), nullptr };
            if ( ::posix_spawn( &pid_, self_path, nullptr, nullptr, argv, environ ) != 0 )
                std::abort();
#       endif
        }
        child_process( child_process const & ) = delete;
        child_process & operator=( child_process const & ) = delete;

        // The exit code, or -1 when the child did not exit in time (it is then
        // killed).
        int join()
        {
#       ifdef _WIN32
            int code{ -1 };
            if ( ::WaitForSingleObject( process_, static_cast<DWORD>( std::chrono::milliseconds{ patience }.count() ) ) == WAIT_OBJECT_0 )
            {
                DWORD exit_code;
                ::GetExitCodeProcess( process_, &exit_code );
                code = static_cast<int>( exit_code );
            }
            else
            {
                ::TerminateProcess( process_, 9 );
                ::WaitForSingleObject( process_, INFINITE );
            }
            ::CloseHandle( process_ );
            return code;
#       else
            auto const deadline{ std::chrono::steady_clock::now() + patience };
            for ( ; ; )
            {
                int status;
                if ( ::waitpid( pid_, &status, WNOHANG ) == pid_ )
                    return WIFEXITED( status ) ? WEXITSTATUS( status ) : 128 + WTERMSIG( status );
                if ( std::chrono::steady_clock::now() > deadline )
                {
                    ::kill( pid_, SIGKILL );
                    ::waitpid( pid_, &status, 0 );
                    return -1;
                }
                std::this_thread::sleep_for( 5ms );
            }
#       endif
        }

    private:
#   ifdef _WIN32
        HANDLE process_{};
#   else
        pid_t  pid_{};
#   endif
    }; // class child_process

    constexpr std::string_view exit_with_a_task_argument{ "--exit-with-a-task-in-a-module" };

    // Run by the child: leaves a running task in a static of the module, and
    // exits. The static's destructor ends the task during the exit: on Windows
    // after ExitProcess has already ended the task's thread.
    int exit_with_a_task_in_a_module()
    {
        test_module module;
        if ( !module || !module.start() )
            return 1;
        module.keep();
        return 0;
    }
} // anonymous namespace

// When the wait returns, the task's thread runs nothing of the module that
// started the task any more, so the module may be unloaded right after.
TEST( LongTask, AModuleMayBeUnloadedRightAfterItsTaskEnds )
{
    for ( int round{ 0 }; round < 200; ++round )
    {
        {
            test_module module;
            ASSERT_TRUE( module );
            ASSERT_TRUE( module.start() );
            module.stop();
        }
        ASSERT_FALSE( test_module::loaded() ) << "the module stayed loaded, so the test proves nothing";
    }
}

// A module's static that holds a running task ends it during the exit of the
// process, and the exit does not hang on it (on Windows, the task's thread is
// gone by then).
TEST( LongTask, AProcessExitsWithARunningTaskInAModule )
{
    child_process child{ exit_with_a_task_argument.data() };
    EXPECT_EQ( child.join(), 0 );
}
#endif // SWEATER_LONG_TASK_TEST_MODULE

int main( int argc, char * argv[] )
{
#ifdef SWEATER_LONG_TASK_TEST_MODULE
    self_path = argv[ 0 ];
    if ( ( argc == 2 ) && ( argv[ 1 ] == exit_with_a_task_argument ) )
        return exit_with_a_task_in_a_module();
#endif
    ::testing::InitGoogleTest( &argc, argv );
    return RUN_ALL_TESTS();
}
