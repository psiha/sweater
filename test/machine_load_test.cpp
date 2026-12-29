//==============================================================================
// Spreads that leave CPUs to everything else that runs on the machine
// (machine_load.hpp): the kernel's count, what a spread gets by it, and that
// the pool does not take its own threads for those of others.
//==============================================================================

#include <psi/sweater/impls/generic.hpp>
#include <psi/sweater/machine_load.hpp>

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <unistd.h>
//------------------------------------------------------------------------------
namespace psi::sweater::generic
{
//------------------------------------------------------------------------------

namespace test_events
{
    std::atomic<std::uint32_t> asleep{ 0 }; // workers that found nothing to do and wait for a signal
    std::atomic<std::uint64_t> wakes { 0 }; // how often one was woken
} // namespace test_events
void events::worker_sleep_begin( hardware_concurrency_t /*worker_index*/ ) noexcept { ++test_events::asleep; }
void events::worker_sleep_end  ( hardware_concurrency_t /*worker_index*/ ) noexcept { ++test_events::wakes; --test_events::asleep; }

namespace
{
    using test::detached;
    using test::spin_for;
    using test::wait_for;

    using iterations_t = shop::iterations_t;

    // A file with the text of /proc/loadavg that the test decides.
    class load_file
    {
    public:
        load_file() { set( 1 ); }
        ~load_file() { std::fclose( file_ ); }

        void set( std::uint32_t const running ) const { write( "0.20 0.18 0.12 " + std::to_string( running ) + "/999 11206\n" ); }
        void write( std::string_view const text ) const
        {
            ASSERT_EQ( ::ftruncate( ::fileno( file_ ), 0 ), 0 );
            ASSERT_EQ( ::pwrite( ::fileno( file_ ), text.data(), text.size(), 0 ), static_cast<::ssize_t>( text.size() ) );
        }
        char const * path() const noexcept { return path_.c_str(); }

    private:
        std::FILE * const file_{ std::tmpfile() };
        std::string const path_{ "/proc/self/fd/" + std::to_string( ::fileno( file_ ) ) };
    };

    // The threads of this process that do not sleep, by the kernel.
    std::uint32_t threads_awake()
    {
        std::uint32_t awake{ 0 };
        for ( auto const & thread : std::filesystem::directory_iterator{ "/proc/self/task" } )
        {
            std::ifstream stat{ thread.path() / "stat" };
            std::string   text;
            std::getline( stat, text );
            auto const name_end{ text.rfind( ')' ) }; // "11206 (name) S ..."
            awake += ( name_end != text.npos ) && !text.substr( name_end ).starts_with( ") S" );
        }
        return awake;
    }
} // anonymous namespace

TEST( MachineLoad, ReadsTheNumberOfRunningThreads )
{
    EXPECT_EQ( machine_load::parse_running_threads( "0.20 0.18 0.12 1/80 11206\n"            ), 1U     );
    EXPECT_EQ( machine_load::parse_running_threads( "120.20 99.18 100.12 4096/80000 11206\n" ), 4096U );
    EXPECT_EQ( machine_load::parse_running_threads( "0.20 0.18 0.12 17/"                     ), 17U    );
    for ( auto const text : { "", " ", "   ", "0.20", "0.20 0.18 0.12", "0.20 0.18 0.12 ", "0.20 0.18 0.12 1", "0.20 0.18 0.12 12", "0.20 0.18 0.12 /80 11206", "0.20 0.18 0.12 -1/80 11206", "0.20 0.18 0.12 x/80 11206", "no load at all" } )
        EXPECT_EQ( machine_load::parse_running_threads( text ), 0U ) << text;
}

TEST( MachineLoad, ASpreadGetsAllOrHalfOfTheFreeCpus )
{
    load_file const file;
    struct { std::uint32_t minimum, others, busy; hardware_concurrency_t wanted, workers; } const cases[] // on 32 CPUs
    {
        { 4,   0,  1, 31, 31 },
        { 4,   0,  1,  9,  9 },
        { 4,   3,  1, 31, 28 }, // fewer others than the minimum: all that is free
        { 4,   3, 20, 31, 28 }, // then the busy workers of the pool do not matter
        { 4,   4,  1, 31, 13 },
        { 4,  15,  1, 31,  8 },
        { 4,  15,  1,  6,  6 },
        { 4,  15, 11, 31,  3 },
        { 4,  24,  1, 31,  3 },
        { 4,  31,  1, 31,  3 },
        { 4, 500, 90, 31,  3 },
        { 1,  29,  1, 31,  1 },
        { 1,  30,  1, 31,  0 },
        { 1,   0, 20, 31, 31 },
    };
    for ( auto const & test : cases )
    {
        machine_load load;
        ASSERT_TRUE( load.start( test.minimum, 32, file.path() ) );
        file.set( test.others + 7 );
        load.look( 7 );
        EXPECT_TRUE( load.limits( test.wanted ) );
        EXPECT_EQ( load.allowed_workers( test.wanted, test.busy ), test.workers ) << test.others << " others, " << test.busy << " busy";
    }

    machine_load load;
    ASSERT_TRUE ( load.start( 4, 32, file.path() ) );
    EXPECT_FALSE( load.limits( 3 ) );
    EXPECT_TRUE ( load.limits( 4 ) );
    file.set( 2 );
    load.look( 9 ); // more threads of its own than the kernel counts: some have just gone to sleep
    EXPECT_EQ( load.allowed_workers( 31, 1 ), 31 );
}

TEST( MachineLoad, ThereIsNoLimitWithoutACount )
{
    load_file const file;
    machine_load    load;
    EXPECT_FALSE( load.limits( 31 ) );
    EXPECT_FALSE( load.start( 4, 32, "/proc/there is no such file" ) );
    EXPECT_FALSE( load.limits( 31 ) );
    EXPECT_FALSE( load.start( 0, 32, file.path() ) );
    EXPECT_FALSE( load.limits( 31 ) );
    for ( auto const text : { "", "0.20 0.18 0.12" } )
    {
        file.set( 40 );
        ASSERT_TRUE( load.start( 4, 32, file.path() ) );
        EXPECT_EQ( load.allowed_workers( 31, 1 ), 3 ); // before the first look, too
        load.look( 1 );
        EXPECT_EQ( load.allowed_workers( 31, 1 ), 3 );
        file.write( text );
        load.look( 1 );
        EXPECT_FALSE( load.limits( 31 ) );
        EXPECT_EQ   ( load.allowed_workers( 31, 1 ), 31 ); // for a spread that had asked before
        EXPECT_FALSE( load.start( 4, 32, file.path() ) );
    }
}

TEST( MachineLoad, OneLookServesForAWhile )
{
    machine_load load;
    EXPECT_TRUE ( load.look_is_due( 1'000'000 ) );
    EXPECT_FALSE( load.look_is_due( 1'000'000 ) );
    EXPECT_FALSE( load.look_is_due( 1'099'999 ) );
    EXPECT_TRUE ( load.look_is_due( 1'100'000 ) );
    EXPECT_FALSE( load.look_is_due( 1'199'999 ) );
}

namespace
{
    // The pool gets everything it wants, 1 thread, or half of what is free, by
    // a count that this test writes.
    struct MachineLoadShop : ::testing::Test
    {
        void SetUp() override
        {
            if ( ( workers < 2 ) || ( workers + 1U < online ) )
                GTEST_SKIP() << "needs two workers, and one for every CPU but the caller's";
            ASSERT_TRUE( pool.limit_by_machine_load( 1, file.path() ) );
        }

        // Waits until the workers sleep, except for those that the test keeps
        // busy, and until the next spread looks at the file.
        void let_them_sleep( std::uint32_t const busy = 0 ) const
        {
            // A worker that was signalled, but has not got a CPU yet, is not idle
            // any more and still counts as asleep, but the kernel says that it
            // is awake. It may have been signalled after this looked at it, by
            // a worker that slept by the time this looked at that one. So this
            // looks twice, and none may have woken since before the first look.
            EXPECT_TRUE( wait_for( [ & ]
            {
                auto const wakes{ test_events::wakes.load() };
                auto const sleep{ [ & ] { return ( threads_awake() == busy + 1 ) && ( test_events::asleep == test::worker_threads( pool ) - busy ); } };
                return sleep() && sleep() && ( test_events::wakes == wakes );
            } ) );
            std::this_thread::sleep_for( std::chrono::nanoseconds{ machine_load::nanoseconds_per_look } );
        }

        // Counts the threads that run chunks of a spread. The chunks take long
        // enough for all that are expected, and any that must not come.
        class participants
        {
        public:
            explicit participants( std::uint32_t const workers ) : expected_{ workers + 1U } {}

            void operator()( iterations_t, iterations_t ) noexcept
            {
                {
                    std::scoped_lock const lock{ mutex_ };
                    threads_.insert( std::this_thread::get_id() );
                    count_ = static_cast<std::uint32_t>( threads_.size() );
                }
                spin_for( [ & ] { return count_ >= expected_; } );
                std::this_thread::sleep_for( std::chrono::milliseconds{ 2 } );
            }
            std::uint32_t workers() const noexcept { return count_ - 1; } // besides the caller

        private:
            std::uint32_t        const expected_;
            std::atomic<std::uint32_t> count_{ 0 };
            std::mutex                 mutex_;
            std::set<std::thread::id>  threads_;
        };

        std::uint32_t workers_in_a_spread( std::uint32_t const expected )
        {
            participants work{ expected };
            // one chunk for each thread that could take part
            pool.spread_the_sweat( static_cast<iterations_t>( workers + 1 ), [ & ]( iterations_t const begin, iterations_t const end ) noexcept { work( begin, end ); } );
            return work.workers();
        }

        // By the rule, with a minimum of one thread.
        std::uint32_t expected( std::uint32_t const others, std::uint32_t const busy ) const noexcept
        {
            return std::min( workers, others ? ( online - std::min( online, others + busy ) ) / 2 : online - 1 );
        }

        load_file     const file   ;
        shop                pool   ;
        std::uint32_t const workers{ static_cast<std::uint32_t>( pool.number_of_workers() - 1 ) };
        std::uint32_t const online { static_cast<std::uint32_t>( ::sysconf( _SC_NPROCESSORS_ONLN ) ) };
    };
} // anonymous namespace

TEST_F( MachineLoadShop, ASpreadLeavesCpusToOtherThreads )
{
    for ( auto const others : { 0U, 1U, online / 2, online, 10 * online } )
    {
        let_them_sleep();
        file.set( others + 1 ); // and the caller
        EXPECT_EQ( workers_in_a_spread( expected( others, 1 ) ), expected( others, 1 ) ) << others << " others";
    }
    EXPECT_FALSE( pool.limit_by_machine_load( 0 ) );
    let_them_sleep();
    EXPECT_EQ( workers_in_a_spread( workers ), workers );
}

TEST_F( MachineLoadShop, AnAwaitedSpreadLeavesCpusToOtherThreads )
{
    for ( auto const others : { 0U, 1U, 10 * online } )
    {
        let_them_sleep();
        file.set( others + 1 );
        participants      work  { expected( others, 1 ) };
        std::atomic<bool> done  { false };
        auto const        await_spread
        {
            [ & ]() -> detached
            {
                co_await pool.spread_async( static_cast<iterations_t>( workers + 1 ), [ & ]( iterations_t const begin, iterations_t const end ) noexcept { work( begin, end ); } );
                done = true;
            }
        };
        await_spread();
        ASSERT_TRUE( spin_for( [ & ] { return done.load(); } ) );
        EXPECT_EQ( work.workers(), expected( others, 1 ) ) << others << " others";
    }
}

TEST_F( MachineLoadShop, BusyWorkersAreNotOthers )
{
    std::atomic<bool> release{ false }, busy{ false };
    pool.fire_and_forget( [ & ]() noexcept { busy = true; spin_for( [ & ] { return release.load(); } ); } );
    ASSERT_TRUE( spin_for( [ & ] { return busy.load(); } ) );
    for ( auto const others : { 0U, 1U } )
    {
        let_them_sleep( 1 );
        file.set( others + 2 ); // it and the caller
        auto const expected_workers{ std::min( test::worker_threads( pool ) - 1, expected( others, 2 ) ) };
        EXPECT_EQ( workers_in_a_spread( expected_workers ), expected_workers ) << others << " others";
    }
    release = true;
    EXPECT_TRUE( test::settles( pool ) ); // the item reads release until it ends
}

// The pool has all the CPUs, and its workers are busy only until the spread that
// opened this one runs out of chunks.
TEST_F( MachineLoadShop, BusyWorkersDoNotLimitASpreadWhenNothingElseRuns )
{
    let_them_sleep();
    file.set( 1 );
    std::atomic<std::uint32_t> in    { 0       };
    std::atomic<bool>          inner { false   };
    participants               work  { workers };
    auto const                 caller{ std::this_thread::get_id() };
    pool.spread_the_sweat( static_cast<iterations_t>( workers + 1 ), [ & ]( iterations_t, iterations_t ) noexcept
    {
        ++in;
        spin_for( [ & ] { return in > workers; } );
        if ( std::this_thread::get_id() != caller )
        {
            spin_for( [ & ] { return inner.load(); } );
            return;
        }
        file.set( workers + 1 ); // all of the pool, and the caller
        std::this_thread::sleep_for( std::chrono::milliseconds{ 1 } ); // until the next look is due
        pool.spread_the_sweat( static_cast<iterations_t>( workers + 1 ), [ & ]( iterations_t const begin, iterations_t const end ) noexcept { inner = true; work( begin, end ); } );
    } );
    EXPECT_EQ( work.workers(), workers );
}

#if PSI_SWEATER_SPIN_BEFORE_SUSPENSION
// A worker that waits for work spins before it sleeps, and the kernel counts it.
TEST_F( MachineLoadShop, WorkersThatSpinAreNotOthers )
{
    file.set( workers + 1 );
    std::atomic<std::uint32_t> most_inside{ 0 };
    for ( auto round{ 0 }; ( round < 5000 ) && ( most_inside < 2 ); ++round )
    {
        // Without a limit, so that every worker runs, and is about to spin when the next one starts
        pool.limit_by_machine_load( 0 );
        std::atomic<std::uint32_t> in{ 0 };
        pool.spread_the_sweat( static_cast<iterations_t>( workers + 1 ), [ & ]( iterations_t, iterations_t ) noexcept { ++in; spin_for( [ & ] { return in > workers; } ); } );
        ASSERT_TRUE( pool.limit_by_machine_load( 1, file.path() ) );
        std::atomic<std::uint32_t> inside{ 0 };
        pool.spread_the_sweat( static_cast<iterations_t>( workers + 1 ), [ & ]( iterations_t, iterations_t ) noexcept
        {
            auto const now{ ++inside };
            for ( auto most{ most_inside.load() }; ( now > most ) && !most_inside.compare_exchange_weak( most, now ); ) {}
            std::this_thread::sleep_for( std::chrono::microseconds{ 100 } );
            --inside;
        } );
    }
    EXPECT_GE( most_inside, 2U ) << "no spread got a worker";
}
#endif // PSI_SWEATER_SPIN_BEFORE_SUSPENSION

TEST_F( MachineLoadShop, TheLimitEndsWhenTheFileCannotBeRead )
{
    file.set( 10 * online );
    EXPECT_EQ( workers_in_a_spread( 0 ), 0U );
    file.write( "" );
    for ( auto const others : { 0U, 10 * online } ) // it does not come back by itself
    {
        let_them_sleep();
        EXPECT_EQ( workers_in_a_spread( workers ), workers );
        file.set( others );
    }
}

TEST_F( MachineLoadShop, SpreadsOfManyThreadsAreCompleteWithTheRealLoad )
{
    ASSERT_TRUE( pool.limit_by_machine_load( 1 ) );
    std::atomic<std::uint64_t> sum{ 0 };
    {
        std::vector<std::jthread> callers;
        for ( auto caller{ 0 }; caller < 4; ++caller )
        {
            callers.emplace_back( [ & ]
            {
                for ( auto round{ 0 }; round < 500; ++round )
                    pool.spread_the_sweat( 100, [ & ]( iterations_t const begin, iterations_t const end ) noexcept { sum += end - begin; } );
            } );
        }
    }
    EXPECT_EQ( sum, 4U * 500 * 100 );
}

//------------------------------------------------------------------------------
} // namespace psi::sweater::generic
//------------------------------------------------------------------------------
