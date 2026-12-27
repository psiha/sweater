//==============================================================================
// Processes that share the CPUs (cpu_sharing.hpp): how many helpers a spread
// may have beside the spreads of other processes, that every spread is counted
// while it runs and not after it, and, on Linux, what happens when the other
// process is killed, stopped or replaced.
//==============================================================================

#include <psi/sweater/impls/generic.hpp>
#include <psi/sweater/spread_each.hpp>

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

#ifdef __linux__
#include <fcntl.h>
#include <signal.h>
#include <string>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
//------------------------------------------------------------------------------
namespace psi::sweater::generic
{
//------------------------------------------------------------------------------

namespace
{
    using test::spin_for;
    using test::wait_for;

    using iterations_t = shop::iterations_t;

    constexpr std::uint64_t open_spreads( std::uint64_t const spreads, std::uint64_t const helpers ) noexcept { return spreads | ( helpers << 32 ); }

    // The other processes of these tests are entries that the test writes. They
    // last unless the test says that they have ended.
    struct sharing final : cpu_sharing
    {
        sharing( shared_counts & all, std::uint32_t const own_entry, std::uint32_t const cpus ) : cpu_sharing{ all, own_entry, cpus }, counts{ all } {}

        void clear_if_ended( std::uint32_t const entry ) noexcept override
        {
            ++looks[ entry ];
            if ( others_ended )
                counts.entries[ entry ].open_spreads = 0;
        }

        shared_counts &            counts                 ;
        std::atomic<bool>          others_ended { false };
        std::atomic<std::uint32_t> looks[ max_processes ]{};
    };

    struct shared_with_entries
    {
        shared_with_entries( std::uint32_t const own_entry, std::uint32_t const cpus, std::uint32_t const processes )
            :
            own{ *counts, own_entry, cpus }
        {
            counts->entries_used = processes;
        }

        std::atomic<std::uint64_t> & entry( std::uint32_t const index ) noexcept { return counts->entries[ index ].open_spreads; }

        std::unique_ptr<cpu_sharing::shared_counts> counts{ std::make_unique<cpu_sharing::shared_counts>() };
        sharing                                     own   ;
    };
} // anonymous namespace

TEST( CpuSharing, ASpreadGetsWhatTheOthersLeaveOrAnEqualShare )
{
    struct
    {
        char const *               name  ;
        std::uint32_t              cpus  ;
        std::uint64_t              own   ;
        std::vector<std::uint64_t> others;
        hardware_concurrency_t     wanted, allowed;
    } const cases[]
    {
        { "no other process"                     , 32, 0                     , {}                                                   , 31, 31 },
        { "no other process, own spreads open"   , 32, open_spreads( 3, 93 ) , {}                                                   , 31, 31 },
        { "seven idle processes"                 , 32, open_spreads( 1, 31 ) , std::vector<std::uint64_t>( 7, 0 )                   , 31, 31 },
        { "more wanted than there are CPUs"      ,  4, 0                     , { 0 }                                                , 31, 31 },
        { "the other uses every CPU"             , 32, 0                     , { open_spreads( 1, 31 ) }                            , 31, 15 },
        { "the same, for a second spread"        , 32, open_spreads( 1, 15 ) , { open_spreads( 1, 31 ) }                            , 31,  7 },
        { "the same, beside four without helpers", 32, open_spreads( 4,  0 ) , { open_spreads( 1, 31 ) }                            , 31, 11 },
        { "the other uses more than there are"   , 32, 0                     , { open_spreads( 9, 60'000 ) }                        , 31, 15 },
        { "the other uses four"                  , 32, 0                     , { open_spreads( 1,  3 ) }                            , 31, 27 },
        { "the same, few wanted"                 , 32, 0                     , { open_spreads( 1,  3 ) }                            ,  5,  5 },
        { "the other runs on its caller alone"   , 32, 0                     , { open_spreads( 1,  0 ) }                            , 31, 30 },
        { "own spreads use more than is left"    , 32, open_spreads( 1, 31 ) , { open_spreads( 1,  0 ) }                            , 31, 14 },
        { "one busy among idle ones"             , 32, 0                     , { 0, 0, open_spreads( 1, 31 ), 0 }                   , 31, 15 },
        { "eight busy processes"                 , 32, 0                     , std::vector<std::uint64_t>(  7, open_spreads( 1, 3 ) ), 31,  3 },
        { "the same, for a second spread"        , 32, open_spreads( 1,  3 ) , std::vector<std::uint64_t>(  7, open_spreads( 1, 3 ) ), 31,  1 },
        { "more busy processes than CPUs"        , 32, 0                     , std::vector<std::uint64_t>( 39, open_spreads( 1, 0 ) ), 31,  0 },
        { "two CPUs"                             ,  2, 0                     , { open_spreads( 1,  1 ) }                            , 31,  0 },
    };
    for ( auto const & test : cases )
    {
        // entries of others below and above the own one
        auto const          own_entry{ static_cast<std::uint32_t>( test.others.size() / 2 ) };
        shared_with_entries shared{ own_entry, test.cpus, static_cast<std::uint32_t>( test.others.size() + 1 ) };
        shared.entry( own_entry ) = test.own;
        for ( std::uint32_t other{ 0 }; other < test.others.size(); ++other )
            shared.entry( other + ( other >= own_entry ) ) = test.others[ other ];
        EXPECT_EQ( shared.own.allowed_helpers( test.wanted ), test.allowed ) << test.name;

        // Only a limited spread looks for processes that have ended: at one of
        // the others that have a spread open, at each of them in its turn.
        for ( auto more{ std::ranges::count_if( test.others, []( auto const open ) { return open != 0; } ) }; more > 1; --more )
            shared.own.allowed_helpers( test.wanted );
        EXPECT_EQ( shared.own.looks[ own_entry ], 0U ) << test.name;
        for ( std::uint32_t other{ 0 }; other < test.others.size(); ++other )
            EXPECT_EQ( shared.own.looks[ other + ( other >= own_entry ) ], ( test.allowed < test.wanted ) && test.others[ other ] ) << test.name;
    }
}

TEST( CpuSharing, OneSpreadClearsAllTheProcessesThatHaveEnded )
{
    shared_with_entries shared{ 1, 32, 5 };
    for ( auto const other : { 0U, 2U, 4U } )
        shared.entry( other ) = open_spreads( 1, 31 );
    EXPECT_EQ( shared.own.allowed_helpers( 31 ), 7 );
    shared.own.others_ended = true;
    EXPECT_EQ( shared.own.allowed_helpers( 31 ), 31 );
}

TEST( CpuSharing, AProcessShrinksToItsShareWithItsNextSpread )
{
    auto const counts{ std::make_unique<cpu_sharing::shared_counts>() };
    sharing    first { *counts, 0, 32 };
    sharing    second{ *counts, 1, 32 };

    auto const before{ first.open( first.allowed_helpers( 31 ), false ) };
    EXPECT_EQ( counts->entries[ 0 ].open_spreads, open_spreads( 1, 31 ) );

    auto const newcomer{ second.open( second.allowed_helpers( 31 ), false ) };
    EXPECT_EQ( counts->entries[ 1 ].open_spreads, open_spreads( 1, 15 ) );

    before.close();
    auto const after{ first.open( first.allowed_helpers( 31 ), false ) };
    EXPECT_EQ( counts->entries[ 0 ].open_spreads, open_spreads( 1, 15 ) );

    newcomer.close();
    after   .close();
    EXPECT_EQ( first.allowed_helpers( 31 ), 31 );
}

namespace
{
    // A shop whose process has the first of four entries.
    struct CpuSharingShop : ::testing::Test
    {
        void SetUp() override
        {
            if ( pool.number_of_workers() < 3 )
                GTEST_SKIP() << "needs two workers beside the calling thread";
            pool.share_cpus( &shared.own );
        }

        // What the others have open, and the helpers that this leaves to a
        // spread of the shop.
        struct limit_case { std::uint64_t others[ 3 ]; std::uint32_t helpers; };
        std::vector<limit_case> limits() const
        {
            return
            {
                { { 0                   , 0                   , 0                    }, all_helpers },
                { { open_spreads( 1, 3 ), 0                   , 0                    }, 1           },
                { { open_spreads( 1, 0 ), open_spreads( 1, 0 ), open_spreads( 1, 0 ) }, 0           }
            };
        }
        void set( limit_case const & others )
        {
            for ( std::uint32_t other{ 0 }; other < 3; ++other )
                shared.entry( other + 1 ) = others.others[ other ];
        }

        std::uint64_t own() noexcept { return shared.entry( 0 ); }

        shared_with_entries shared     { 0, 4, 4 };
        shop                pool       ;
        std::uint32_t const all_helpers{ pool.number_of_workers() - 1U };
    };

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
} // anonymous namespace

TEST_F( CpuSharingShop, ASpreadIsLimitedAndCountedWhileItRuns )
{
    for ( auto const & limit : limits() )
    {
        set( limit );
        std::atomic<std::uint32_t> wrong_counts{ 0 };
        std::mutex                 mutex;
        std::set<std::thread::id>  threads;
        auto const piece
        {
            [ & ]( iterations_t, iterations_t ) noexcept
            {
                wrong_counts += ( own() != open_spreads( 1, limit.helpers ) );
                std::this_thread::sleep_for( std::chrono::microseconds{ 200 } ); // time for others to join
                std::scoped_lock const lock{ mutex };
                threads.insert( std::this_thread::get_id() );
            }
        };
        pool.spread_the_sweat( 1024, piece );
        EXPECT_EQ( wrong_counts  , 0U                 );
        EXPECT_LE( threads.size(), limit.helpers + 1U );
        EXPECT_EQ( own()         , 0U                 );
    }
}

TEST_F( CpuSharingShop, ASpreadWhoseWorkThrowsIsCountedOnlyWhileItRuns )
{
    for ( auto const & limit : limits() )
    {
        set( limit );
        std::atomic<std::uint32_t> wrong_counts{ 0 };
        EXPECT_THROW
        (
            spread_each( pool, 1024, [ & ]( iterations_t ) { wrong_counts += ( own() != open_spreads( 1, limit.helpers ) ); throw std::runtime_error{ "" }; } ),
            std::runtime_error
        );
        EXPECT_EQ( wrong_counts, 0U );
        EXPECT_EQ( own()       , 0U );
    }
}

// The helpers hold the spread open after the awaiting thread has left it.
TEST_F( CpuSharingShop, AnAwaitedSpreadIsCountedUntilItsLastHelperLeaves )
{
    for ( auto const & limit : limits() )
    {
        set( limit );
        std::atomic<std::uint32_t> wrong_counts{ 0 };
        std::atomic<bool>          helper_in   { false }, release{ false }, done{ false };
        std::uint64_t              count_after { 1 };
        auto const                 caller      { std::this_thread::get_id() };
        auto const                 piece
        {
            [ & ]( iterations_t, iterations_t ) noexcept
            {
                wrong_counts += ( own() != open_spreads( 1, limit.helpers ) );
                if ( std::this_thread::get_id() != caller )
                {
                    helper_in = true;
                    spin_for( [ & ] { return release.load(); } );
                }
                else if ( limit.helpers )
                {
                    spin_for( [ & ] { return helper_in.load(); } );
                }
            }
        };
        auto const await_spread
        {
            [ & ]() -> detached
            {
                co_await pool.spread_async( 1024, piece );
                count_after = own();
                done        = true;
            }
        };
        await_spread();
        EXPECT_EQ( done , !limit.helpers                                     );
        EXPECT_EQ( own(), limit.helpers ? open_spreads( 1, limit.helpers ) : 0 );
        release = true;
        ASSERT_TRUE( spin_for( [ & ] { return done.load(); } ) );
        EXPECT_EQ( wrong_counts, 0U );
        EXPECT_EQ( count_after , 0U );
    }
}

TEST_F( CpuSharingShop, ANestedSpreadAddsOnlyItsHelpers )
{
    std::atomic<std::uint32_t> wrong_counts{ 0 };
    pool.spread_the_sweat( 2, [ & ]( iterations_t const start, iterations_t ) noexcept
    {
        if ( start )
            return;
        pool.spread_the_sweat( 1024, [ & ]( iterations_t, iterations_t ) noexcept
        {
            auto const count  { own() };
            auto const helpers{ count >> 32 };
            // one of the outer spread; one worker less can help if a worker opened the inner one
            wrong_counts += ( static_cast<std::uint32_t>( count ) != 1 ) || ( helpers < all_helpers ) || ( helpers > all_helpers + 1 );
        } );
        wrong_counts += ( own() != open_spreads( 1, 1 ) );
    } );
    EXPECT_EQ( wrong_counts, 0U );
    EXPECT_EQ( own()       , 0U );
}

TEST_F( CpuSharingShop, ASpreadThatFindsNoSlotCountsNoHelpers )
{
    std::uint32_t const levels   { 100 + 8 * all_helpers }; // more than the shop has slots
    std::uint64_t       innermost{ 0 };
    auto const recurse
    {
        [ & ]( auto const & self, std::uint32_t const level ) noexcept -> void
        {
            if ( level == levels )
                innermost = own();
            else
                pool.spread_the_sweat( 2, [ & ]( iterations_t const start, iterations_t ) noexcept { if ( !start ) self( self, level + 1 ); } );
        }
    };
    recurse( recurse, 0 );
    EXPECT_GT( innermost, open_spreads( 1, 0      ) );
    EXPECT_LT( innermost, open_spreads( 0, levels ) );
    EXPECT_EQ( own()    , 0U                        );
}

TEST_F( CpuSharingShop, OnlySpreadsThatWantHelpersAreCountedAndOnlyWhileShared )
{
    set( { { open_spreads( 1, 3 ), 0, 0 }, 1 } );
    std::uint64_t count{ 1 };
    pool.spread_the_sweat( 1, [ & ]( iterations_t, iterations_t ) noexcept { count = own(); } );
    EXPECT_EQ( count, 0U );

    pool.share_cpus( nullptr );
    std::atomic<std::uint64_t> counts{ 0 };
    pool.spread_the_sweat( 1024, [ & ]( iterations_t, iterations_t ) noexcept { counts += own(); } );
    EXPECT_EQ( counts, 0U );
}

TEST_F( CpuSharingShop, NothingStaysCountedAfterTheSpreadsOfManyThreads )
{
    std::atomic<std::uint64_t> uncounted{ 0 };
    {
        std::vector<std::jthread> callers;
        for ( std::uint32_t caller{ 0 }; caller < 8; ++caller )
        {
            callers.emplace_back( [ &, caller ]
            {
                for ( std::uint32_t round{ 0 }; round < 500; ++round )
                {
                    shared.entry( 1 + caller % 3 ) = ( round % 3 ) ? open_spreads( 1, round % 5 ) : 0;
                    pool.spread_the_sweat( 2 + ( caller + round ) % 60, [ & ]( iterations_t const start, iterations_t ) noexcept
                    {
                        uncounted += !own();
                        if ( !start )
                            pool.spread_the_sweat( 8, [ & ]( iterations_t, iterations_t ) noexcept { uncounted += !own(); } );
                    } );
                }
            } );
        }
    }
    EXPECT_EQ( uncounted, 0U );
    EXPECT_EQ( own()    , 0U );
}

#ifdef __linux__

namespace
{
    // What the processes of a test share. The locks of the two entries are
    // files in memory, which each process opens for itself: a lock belongs to
    // the open file, and a child would otherwise hold the locks of its parent.
    struct shared_by_processes
    {
        cpu_sharing::shared_counts counts;
        std::atomic<bool>          inside_spread;
        std::atomic<bool>          release;
    };

    struct two_processes : ::testing::Test
    {
        ~two_processes() override
        {
            ::munmap( &shared, sizeof( shared ) );
            for ( auto const file : lock_files )
                ::close( file );
        }

        shared_by_processes & shared
        {
            *static_cast<shared_by_processes *>( ::mmap( nullptr, sizeof( shared_by_processes ), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0 ) )
        };
        int const lock_files[ 2 ]{ ::memfd_create( "entry 0", 0 ), ::memfd_create( "entry 1", 0 ) };

        std::uint64_t count_of( std::uint32_t const entry ) const noexcept { return shared.counts.entries[ entry ].open_spreads; }
    };
    using CpuSharingProcesses = two_processes;

    struct entry_locks
    {
        entry_locks( two_processes const & test, std::uint32_t const own_entry )
            :
            locks { reopened( test.lock_files[ 0 ] ), reopened( test.lock_files[ 1 ] ) },
            locked{ ::flock( locks[ own_entry ], LOCK_EX ) == 0 }
        {}
        ~entry_locks()
        {
            for ( auto const lock : locks )
                ::close( lock );
        }

        static int reopened( int const file ) { return ::open( ( "/proc/self/fd/" + std::to_string( file ) ).c_str(), O_RDWR | O_CLOEXEC ); }

        int  const locks[ 2 ];
        bool const locked    ;
    };

    // A process that owns an entry for as long as it holds the entry's lock.
    struct entry_owner final : entry_locks, cpu_sharing
    {
        entry_owner( two_processes const & test, std::uint32_t const own_entry, std::uint32_t const cpus )
            :
            entry_locks{ test, own_entry },
            cpu_sharing{ test.shared.counts, own_entry, cpus },
            counts     { test.shared.counts }
        {}

        void clear_if_ended( std::uint32_t const entry ) noexcept override
        {
            auto const ended{ ::flock( locks[ entry ], LOCK_EX | LOCK_NB ) == 0 };
            if ( called.exchange( true ) )
                overlapped = true;
            if ( ended )
            {
                counts.entries[ entry ].open_spreads = 0;
                ::flock( locks[ entry ], LOCK_UN );
                ++cleared;
            }
            called = false;
        }

        shared_counts &            counts    ;
        std::atomic<bool>          called    { false };
        std::atomic<bool>          overlapped{ false };
        std::atomic<std::uint32_t> cleared   { 0     };
    };

    // Runs `work` in a child, whose exit code is what it returns. Start it
    // while this process has no other thread.
    class child
    {
    public:
        template <typename Work>
        explicit child( Work const & work ) : pid{ ::fork() }
        {
            if ( pid == 0 )
            {
                ::prctl( PR_SET_PDEATHSIG, SIGKILL );
                ::_exit( work() );
            }
        }
        ~child() { kill(); }

        void kill()
        {
            if ( !ended )
            {
                ::kill( pid, SIGKILL );
                ::waitpid( pid, &status, 0 );
                ended = true;
            }
        }
        bool has_ended() { return ended || ( ended = ( ::waitpid( pid, &status, WNOHANG ) == pid ) ); }
        int  exit_code() { return ( wait_for( [ this ] { return has_ended(); } ) && WIFEXITED( status ) ) ? WEXITSTATUS( status ) : -1; }

        pid_t const pid;

    private:
        int  status{ 0     };
        bool ended { false };
    };

    // The child of the tests: a spread in entry 1 that stays open until the
    // test releases it.
    int hold_a_spread_open( two_processes const & test, std::uint32_t const cpus )
    {
        entry_owner owner{ test, 1, cpus };
        shop        pool ;
        pool.share_cpus( &owner );
        pool.spread_the_sweat( 1024, [ & ]( iterations_t, iterations_t ) noexcept
        {
            test.shared.inside_spread = true;
            wait_for( [ & ] { return test.shared.release.load(); } );
        } );
        return owner.locked ? 0 : 1;
    }
} // anonymous namespace

TEST_F( CpuSharingProcesses, AKilledProcessStopsCounting )
{
    auto const cpus{ static_cast<std::uint32_t>( thrd_lite::get_hardware_concurrency_max() ) };
    if ( cpus < 2 )
        GTEST_SKIP() << "a spread without helpers cannot be limited";
    auto const  wanted{ static_cast<hardware_concurrency_t>( cpus - 1 ) };
    entry_owner survivor{ *this, 0, cpus };
    for ( std::uint32_t round{ 0 }; round < 1000; ++round )
    {
        shared.inside_spread = false;
        child killed{ [ & ] { return hold_a_spread_open( *this, cpus ); } };
        ASSERT_TRUE( spin_for( [ & ] { return shared.inside_spread.load(); } ) );
        ASSERT_EQ( count_of( 1 ), open_spreads( 1, wanted ) );
        ASSERT_LT( survivor.allowed_helpers( wanted ), wanted );
        killed.kill();
        ASSERT_EQ( count_of( 1 ), open_spreads( 1, wanted ) );
        ASSERT_EQ( survivor.allowed_helpers( wanted ), wanted );
        ASSERT_EQ( count_of( 1 ), 0U );
    }
}

TEST_F( CpuSharingProcesses, AStoppedProcessKeepsItsShareAndHoldsNobodyUp )
{
    auto const cpus{ static_cast<std::uint32_t>( thrd_lite::get_hardware_concurrency_max() ) };
    if ( cpus < 2 )
        GTEST_SKIP() << "a spread without helpers cannot be limited";
    child stopped{ [ & ] { return hold_a_spread_open( *this, cpus ); } };
    ASSERT_TRUE( spin_for( [ & ] { return shared.inside_spread.load(); } ) );
    ::kill( stopped.pid, SIGSTOP );
    int status{ 0 };
    ASSERT_EQ( ::waitpid( stopped.pid, &status, WUNTRACED ), stopped.pid );
    ASSERT_TRUE( WIFSTOPPED( status ) );

    entry_owner owner{ *this, 0, cpus };
    shop        pool ;
    pool.share_cpus( &owner );
    auto const counts_other_than
    {
        [ & ]( std::uint32_t const helpers )
        {
            std::atomic<std::uint32_t> wrong_counts{ 0 };
            pool.spread_the_sweat( 1024, [ & ]( iterations_t, iterations_t ) noexcept { wrong_counts += ( count_of( 0 ) != open_spreads( 1, helpers ) ); } );
            return wrong_counts.load();
        }
    };
    for ( std::uint32_t round{ 0 }; round < 100; ++round )
        ASSERT_EQ( counts_other_than( cpus / 2 - 1 ), 0U );

    ::kill( stopped.pid, SIGCONT );
    shared.release = true;
    EXPECT_EQ( stopped.exit_code(), 0 );
    EXPECT_EQ( count_of( 1 ), 0U );
    EXPECT_EQ( counts_other_than( cpus - 1 ), 0U );
}

// The threads of this process find an entry that its owner left counted, while
// new owners take the entry again and again.
TEST_F( CpuSharingProcesses, TheCountOfANewOwnerSurvivesTheClearingOfTheOldOne )
{
    child owners{ [ & ]
    {
        for ( std::uint32_t round{ 0 }; round < 5'000; ++round )
        {
            entry_owner owner{ *this, 1, 32 };
            owner.open( 31, false ); // stays: this owner ends without closing it
            // long enough for a clearing that comes late to be seen
            auto const until{ std::chrono::steady_clock::now() + std::chrono::microseconds{ 50 } };
            while ( std::chrono::steady_clock::now() < until )
            {
                if ( count_of( 1 ) != open_spreads( 1, 31 ) )
                    return 1;
            }
        }
        return 0;
    } };
    entry_owner       survivor{ *this, 0, 32 };
    std::atomic<bool> stop    { false };
    {
        std::vector<std::jthread> threads;
        for ( std::uint32_t thread{ 0 }; thread < 4; ++thread )
            threads.emplace_back( [ & ] { while ( !stop ) survivor.allowed_helpers( 31 ); } );
        EXPECT_EQ( owners.exit_code(), 0 );
        stop = true;
    }
    EXPECT_FALSE( survivor.overlapped  );
    EXPECT_GT   ( survivor.cleared, 0U );
}

#endif // Linux

//------------------------------------------------------------------------------
} // namespace psi::sweater::generic
//------------------------------------------------------------------------------
