//==============================================================================
// Processes that share the CPUs (cpu_sharing.hpp): what a spread gets beside
// the open spreads of others, that counts which nobody takes off again are
// forgotten, and that the pool counts every spread while it runs and not after
// it.
//==============================================================================

#include <psi/sweater/cpu_sharing.hpp>
#include <psi/sweater/impls/generic.hpp>

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
//------------------------------------------------------------------------------
namespace psi::sweater::generic
{
//------------------------------------------------------------------------------

namespace
{
    using test::detached;
    using test::spin_for;

    using iterations_t = shop::iterations_t;
    using open_spread  = cpu_sharing::open_spread;
    using spread_kind  = cpu_sharing::spread_kind;
    using enum spread_kind;

    // The layout of the word, written down a second time on purpose: processes
    // of other builds read it.
    struct counted { std::uint32_t threads{ 0 }, spreads{ 0 }; friend bool operator==( counted const &, counted const & ) = default; };
    constexpr std::uint64_t word_of( std::uint64_t const period, counted const current, counted const previous = {} )
    {
        return ( period << 48 ) | ( std::uint64_t{ current.threads } << 36 ) | ( std::uint64_t{ current.spreads } << 24 ) | ( std::uint64_t{ previous.threads } << 12 ) | previous.spreads;
    }

    // The clock of the tests in one process.
    std::atomic<std::uint64_t> now{ 0 };
    std::uint64_t test_clock() noexcept { return now; }

    struct CpuSharing : ::testing::Test
    {
        CpuSharing() { now = 7; }

        cpu_sharing with_cpus( std::uint32_t const cpus ) noexcept { return { word, cpus, test_clock }; }

        cpu_sharing::shared_word word{ 0 };
        cpu_sharing const        shared{ with_cpus( 32 ) };
    };
} // anonymous namespace

TEST_F( CpuSharing, ASpreadGetsWhatTheOthersLeaveOrAnEqualShare )
{
    struct
    {
        char const *           name  ;
        std::uint32_t          cpus  ;
        counted                others;
        hardware_concurrency_t wanted, workers;
        spread_kind            kind{ outermost };
    } const cases[]
    {
        { "alone"                             , 32, {         }, 31, 31 },
        { "alone, few wanted"                 , 32, {         },  5,  5 },
        { "more wanted than there are CPUs"   ,  4, {         }, 31,  3 },
        { "the most that can be wanted"       ,  4, {         }, std::numeric_limits<hardware_concurrency_t>::max(), 3 },
        { "the other uses every CPU"          , 32, { 32,  1  }, 31, 15 },
        { "the other uses four"               , 32, {  4,  1  }, 31, 27 },
        { "the same, few wanted"              , 32, {  4,  1  },  5,  5 },
        { "the others use more than there are", 32, { 90,  3  }, 31,  7 },
        { "a share that is rounded down"      , 32, { 32,  2  }, 31,  9 },
        { "as many spreads as CPUs"           , 32, { 32, 31  }, 31,  0 },
        { "more spreads than CPUs"            , 32, { 60, 60  }, 31,  0 },
        { "one CPU"                           ,  1, {         }, 31,  0 },
        { "nested, its own process alone"     , 32, { 32,  1  }, 31, 31, nested },
        { "nested, beside another"            , 32, { 32,  2  }, 31, 15, nested },
        { "nested, its caller is counted"     , 32, { 10,  2  }, 31, 22, nested },
        { "nested in a forgotten spread"      , 32, {         }, 31, 31, nested },
        { "nested, no CPU left"               , 32, { 32, 32  }, 31,  0, nested },
        { "nested and awaited"                , 32, { 32,  1  }, 31, 15, nested_awaited },
        { "the same, beside another"          , 32, { 32,  2  }, 31,  9, nested_awaited },
        { "the same, its caller is counted"   , 32, { 10,  2  }, 31, 22, nested_awaited },
        { "the same, no CPU left"             , 32, { 32, 32  }, 31,  0, nested_awaited },
    };
    for ( auto const & test : cases )
    {
        // in the current period, in the one before, and in both
        for ( auto const & [ current, previous ] : { std::pair{ test.others, counted{} }, std::pair{ counted{}, test.others }, std::pair{ counted{ test.others.threads / 2, test.others.spreads / 2 }, counted{ test.others.threads - test.others.threads / 2, test.others.spreads - test.others.spreads / 2 } } } )
        {
            auto const before{ word_of( now, current, previous ) };
            word = before;
            {
                open_spread spread;
                EXPECT_EQ( spread.open( with_cpus( test.cpus ), test.wanted, test.kind ), test.workers ) << test.name;
                std::uint32_t const threads{ test.workers + ( ( test.kind == outermost ) ? 1U : 0U ) };
                EXPECT_EQ( spread.is_counted(), threads != 0 ) << test.name;
                EXPECT_EQ( word, before + word_of( 0, { threads, threads && ( test.kind != nested ) } ) ) << test.name;
            }
            EXPECT_EQ( word, before ) << test.name;
        }
    }
}

TEST_F( CpuSharing, CountsAreForgottenAfterTwoPeriods )
{
    for ( std::uint64_t const start : { std::uint64_t{ 7 }, std::uint64_t{ 0xFFFF }, std::uint64_t{ 0x1FFFE } } ) // over the end of the 16 bits, too
    {
        auto const period{ [ = ]( std::uint64_t const after ) { return ( start + after ) & 0xFFFF; } };
        now  = start;
        word = word_of( period( 0 ), {} );
        open_spread old, next, late, last;
        EXPECT_EQ( old .open( shared, 19, outermost ), 19 );
        now = start + 1;
        EXPECT_EQ( next.open( shared,  3, outermost ),  3 );
        EXPECT_EQ( word, word_of( period( 1 ), { 4, 1 }, { 20, 1 } ) );
        old.close(); // from the period before
        EXPECT_EQ( word, word_of( period( 1 ), { 4, 1 } ) );
        EXPECT_EQ( late.open( shared, 31, outermost ), 27 );
        now = start + 2;
        EXPECT_EQ( last.open( shared, 31, outermost ), 9 );
        EXPECT_EQ( word, word_of( period( 2 ), { 10, 1 }, { 32, 2 } ) );
        last.close();
        now = start + 4;
        EXPECT_EQ( last.open( shared, 31, outermost ), 31 );
        next.close(); // they are gone: nothing is taken off the others
        late.close();
        EXPECT_EQ( word, word_of( period( 4 ), { 32, 1 } ) );
    }
}

TEST_F( CpuSharing, AProcessWithAnotherClockDamagesNothing )
{
    open_spread first, other, second;
    now = 5000;
    first .open( shared, 20, outermost );
    now = 100;
    EXPECT_EQ( other.open( shared, 7, outermost ), 7 );
    EXPECT_EQ( word, word_of( 100, { 8, 1 } ) );
    now = 5000;
    EXPECT_EQ( second.open( shared, 3, outermost ), 3 );
    other.close();
    EXPECT_EQ( word, word_of( 5000, { 4, 1 } ) );
    first.close(); // its count was dropped, and it takes off what is left of others, but never more
    EXPECT_EQ( word, word_of( 5000, {} ) );
    second.close();
    EXPECT_EQ( word, word_of( 5000, {} ) );
}

TEST_F( CpuSharing, ASpreadThatDoesNotFitIntoTheWordIsNotCounted )
{
    auto const many_cpus{ with_cpus( 1U << 20 ) };
    for ( auto const & [ others, workers, fits ] : { std::tuple{ counted{ 4092, 5 }, 2U, true }, { counted{ 4092, 5 }, 3U, false }, { counted{ 5, 4094 }, 3U, true }, { counted{ 5, 4095 }, 3U, false } } )
    {
        auto const before{ word_of( now, others, { 4095, 4095 } ) };
        word = before;
        {
            open_spread spread;
            EXPECT_EQ( spread.open( many_cpus, static_cast<hardware_concurrency_t>( workers ), outermost ), workers );
            EXPECT_EQ( word, before + ( fits ? word_of( 0, { workers + 1U, 1 } ) : 0 ) );
        }
        EXPECT_EQ( word, before );
    }
}

namespace
{
    // What the word has to show, by the account of those who opened spreads.
    struct account
    {
        struct entry { std::uint64_t period; counted counts; };
        std::vector<entry> open;

        ::testing::AssertionResult agrees_with( std::uint64_t const word ) const
        {
            auto const period{ word >> 48 };
            counted current, previous;
            for ( auto const & spread : open )
            {
                auto const age{ ( period - spread.period ) & 0xFFFF };
                if ( age > 0x8000 )
                    return ::testing::AssertionFailure() << "the word went back to period " << period << " after " << spread.period;
                if ( age > 1 )
                    continue;
                auto & sums{ age ? previous : current };
                sums.threads += spread.counts.threads;
                sums.spreads += spread.counts.spreads;
            }
            if ( word == word_of( period, current, previous ) )
                return ::testing::AssertionSuccess();
            return ::testing::AssertionFailure() << std::hex << word << " instead of " << word_of( period, current, previous );
        }
    };
} // anonymous namespace

TEST_F( CpuSharing, TheWordIsTheSumOfTheOpenSpreadsAfterRandomSteps )
{
    struct live { std::unique_ptr<open_spread> spread; std::uint64_t period; counted counts; };
    std::mt19937      random{ 5 };
    std::vector<live> lives;
    account           expected;
    std::uint64_t     newest{ 0 }; // the last period in which a spread was counted
    now = 0xFF00;
    word = word_of( now, {} );
    for ( std::uint32_t step{ 0 }; step < 200'000; ++step )
    {
        auto const dice{ random() % 100 };
        if ( ( dice < 50 ) && ( lives.size() < 60 ) )
        {
            auto const kind{ std::array{ nested, nested_awaited, outermost }[ std::min( random() % 16, decltype( random() ){ 2 } ) ] };
            // Some are killed: they are never closed.
            alignas( open_spread ) std::byte killed[ sizeof( open_spread ) ];
            auto const                       dies  { random() % 20 == 0 };
            auto                             spread{ dies ? nullptr : std::make_unique<open_spread>() };
            auto const workers{ ( dies ? *new ( killed ) open_spread : *spread ).open( shared, static_cast<hardware_concurrency_t>( 1 + random() % 40 ), kind ) };
            std::uint32_t const threads{ workers + ( ( kind == outermost ) ? 1U : 0U ) };
            if ( !threads )
                continue; // it left the word as it was
            newest = now;
            account::entry const entry{ now, { threads, kind != nested } };
            expected.open.push_back( entry );
            if ( !dies )
                lives.push_back( { std::move( spread ), entry.period, entry.counts } );
        }
        else if ( ( dice < 97 ) && !lives.empty() )
        {
            std::swap( lives[ random() % lives.size() ], lives.back() );
            auto const & closed{ lives.back() };
            expected.open.erase( std::ranges::find_if( expected.open, [ & ]( auto const & entry ) { return ( entry.period == closed.period ) && ( entry.counts == closed.counts ); } ) );
            lives.pop_back();
        }
        else
        {
            now += ( random() % 20 ) ? 1 : random() % 1000;
        }
        ASSERT_TRUE( expected.agrees_with( word ) ) << "step " << step;
        std::erase_if( expected.open, [ & ]( auto const & entry ) { return entry.period + 1 < newest && std::ranges::none_of( lives, [ & ]( auto const & open ) { return open.period == entry.period; } ); } );
    }
}

namespace
{
    // Another process opens a spread, in the next period, between the moment
    // open() has read the word (or the clock) and its exchange.
    cpu_sharing const * p_shared{ nullptr };
    open_spread       * p_faster{ nullptr };
    std::uint64_t interrupted_clock() noexcept
    {
        auto const read{ now.load() };
        if ( auto const p_spread{ std::exchange( p_faster, nullptr ) } )
        {
            ++now;
            p_spread->open( *p_shared, 31, outermost );
        }
        return read;
    }
} // anonymous namespace

TEST_F( CpuSharing, ASpreadThatIsOvertakenLooksAtTheWordAndTheClockAgain )
{
    cpu_sharing const overtaken{ word, 32, interrupted_clock };
    open_spread faster, slower;
    p_shared = &shared;
    p_faster = &faster;
    EXPECT_EQ( slower.open( overtaken, 31, outermost ), 15 );
    EXPECT_EQ( word, word_of( 8, { 48, 2 } ) );
}

#ifndef _WIN32

namespace
{
    std::uint64_t period_ns{ 0 };
    std::uint64_t short_periods() noexcept { return static_cast<std::uint64_t>( std::chrono::steady_clock::now().time_since_epoch() / std::chrono::nanoseconds{ 1 } ) / period_ns; }

    // Several processes, forked while the test has no other thread.
    struct CpuSharingProcesses : ::testing::Test
    {
        struct shared_state
        {
            cpu_sharing::shared_word   word ;
            std::atomic<std::uint32_t> ready;
            std::atomic<bool>          wrong;
            std::atomic<bool>          stop ;
        };

        ~CpuSharingProcesses() override
        {
            for ( auto const child : children )
            {
                ::kill   ( child, SIGKILL );
                ::waitpid( child, nullptr, 0 );
            }
            ::munmap( &state, sizeof( state ) );
        }

        template <typename Work>
        void start( Work const & work )
        {
            auto const child{ ::fork() };
            ASSERT_GE( child, 0 );
            if ( child == 0 )
            {
                work();
                ::_exit( 0 );
            }
            children.push_back( child );
        }

        // Opens and closes spreads without a pause. When the test is killed,
        // nobody sets stop or kills its children, so they look for themselves
        // whether it is still their parent: now and then, as that is a system
        // call.
        void keep_spreading( std::uint32_t const members ) const
        {
            ++state.ready;
            for ( std::uint32_t round{ 0 }; !state.stop && ( ( round % 1024 ) || ( ::getppid() == parent ) ); ++round )
            {
                open_spread spread;
                spread.open( shared, 31, outermost );
                auto const word{ state.word.load() };
                for ( auto const shift : { 0, 24 } )
                    if ( ( ( ( word >> shift ) & 0xFFF ) > members ) || ( ( ( word >> ( shift + 12 ) ) & 0xFFF ) > members * 32 ) )
                        state.wrong = true;
            }
        }

        shared_state & state
        {
            *static_cast<shared_state *>( ::mmap( nullptr, sizeof( shared_state ), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0 ) )
        };
        cpu_sharing const  shared{ state.word, 32, short_periods };
        pid_t const        parent{ ::getpid() }; // the children keep the value from before the fork
        std::vector<pid_t> children;
    };
} // anonymous namespace

TEST_F( CpuSharingProcesses, NothingStaysCountedWhenAllHaveEnded )
{
    for ( std::uint64_t const period : { 20'000U, 1'000'000U } ) // with the short one nearly every spread sees the period change
    {
        for ( auto const members : { 2U, 4U, 8U } )
        {
            period_ns   = period;
            state.ready = 0;
            state.stop  = false;
            for ( std::uint32_t member{ 0 }; member < members; ++member )
                start( [ & ] { keep_spreading( members ); } );
            ASSERT_TRUE( spin_for( [ & ] { return state.ready == members; } ) );
            std::this_thread::sleep_for( std::chrono::milliseconds{ 50 } );
            state.stop = true;
            for ( auto const child : children )
            {
                int status{ 1 };
                EXPECT_EQ( ::waitpid( child, &status, 0 ), child );
                EXPECT_EQ( status, 0 );
            }
            children.clear();
            EXPECT_FALSE( state.wrong );
            EXPECT_EQ( state.word << 16, 0U );
        }
    }
}

#endif // !Windows

namespace
{
    // A pool that shares its CPUs with processes that this test makes up. The
    // clock stands still, so the counts are exact.
    struct CpuSharingShop : ::testing::Test
    {
        CpuSharingShop() { now = 7; }

        void SetUp() override
        {
            if ( cpus < 3 )
                GTEST_SKIP() << "needs two workers beside the calling thread";
            pool.share_cpus( &shared );
        }

        // Spreads that others have open, on all the CPUs, and what they leave:
        // everything, half of the CPUs, nothing.
        void set_others( std::uint32_t const spreads )
        {
            others  = word_of( now, { spreads ? cpus : 0, spreads } );
            word    = others;
            workers = std::max( 1U, cpus / ( spreads + 1 ) ) - 1;
        }
        std::vector<std::uint32_t> other_spreads() const { return { 0, 1, cpus }; }

        // The word while a spread of the pool is open.
        std::uint64_t with_own( std::uint32_t const own_workers ) const { return others + word_of( 0, { own_workers + 1, 1 } ); }

        static std::uint32_t threads_in( std::uint64_t const word ) noexcept { return static_cast<std::uint32_t>( word >> 36 ) & 0xFFF; }
        static std::uint32_t spreads_in( std::uint64_t const word ) noexcept { return static_cast<std::uint32_t>( word >> 24 ) & 0xFFF; }

        shop                     pool   ;
        std::uint32_t const      cpus   { pool.number_of_workers() };
        cpu_sharing::shared_word word   { word_of( 7, {} ) };
        cpu_sharing const        shared { word, cpus, test_clock };
        std::uint64_t            others { word };
        std::uint32_t            workers{ cpus - 1 };
    };
} // anonymous namespace

TEST_F( CpuSharingShop, ASpreadIsLimitedAndCountedWhileItRuns )
{
    for ( auto const spreads : other_spreads() )
    {
        set_others( spreads );
        std::atomic<std::uint32_t> wrong{ 0 }, inside{ 0 }, most_inside{ 0 };
        pool.spread_the_sweat( 256, [ & ]( iterations_t, iterations_t ) noexcept
        {
            auto const threads{ ++inside };
            for ( auto most{ most_inside.load() }; ( threads > most ) && !most_inside.compare_exchange_weak( most, threads ); ) {}
            wrong += ( word != with_own( workers ) );
            std::this_thread::sleep_for( std::chrono::microseconds{ 200 } ); // time for others to join
            --inside;
        } );
        EXPECT_EQ( wrong      , 0U           );
        EXPECT_LE( most_inside, workers + 1U );
        EXPECT_EQ( word       , others       );
    }
}

// The workers hold the spread open after the awaiting thread has left it.
TEST_F( CpuSharingShop, AnAwaitedSpreadIsCountedUntilItsLastWorkerLeaves )
{
    for ( auto const spreads : other_spreads() )
    {
        set_others( spreads );
        std::atomic<std::uint32_t> wrong    { 0     };
        std::atomic<bool>          worker_in{ false }, release{ false }, done{ false };
        std::uint64_t              after    { 0     };
        auto const                 caller   { std::this_thread::get_id() };
        auto const piece
        {
            [ & ]( iterations_t, iterations_t ) noexcept
            {
                wrong += ( word != with_own( workers ) );
                if ( std::this_thread::get_id() != caller )
                {
                    worker_in = true;
                    spin_for( [ & ] { return release.load(); } );
                }
                else if ( workers )
                {
                    spin_for( [ & ] { return worker_in.load(); } );
                }
            }
        };
        auto const await_spread
        {
            [ & ]() -> detached
            {
                auto spread{ pool.spread_async( 256, piece ) }; // still there when the spread has ended
                co_await spread;
                after = word;
                done  = true;
            }
        };
        await_spread();
        EXPECT_EQ( done, !workers );
        EXPECT_EQ( word, workers ? with_own( workers ) : others );
        release = true;
        ASSERT_TRUE( spin_for( [ & ] { return done.load(); } ) );
        EXPECT_EQ( wrong, 0U     );
        EXPECT_EQ( after, others );
    }
}

TEST_F( CpuSharingShop, ANestedSpreadAddsOnlyTheWorkersThatItGets )
{
    std::atomic<std::uint32_t> wrong{ 0 };
    pool.spread_the_sweat( 2, [ & ]( iterations_t const start, iterations_t ) noexcept
    {
        if ( start )
            return;
        pool.spread_the_sweat( 256, [ & ]( iterations_t, iterations_t ) noexcept
        {
            // one other thread of the outer spread; the inner one gets one worker less if a worker opened it
            auto const inner{ threads_in( word ) - 2 };
            wrong += ( spreads_in( word ) != 1 ) || ( inner < cpus - 2 ) || ( inner > cpus - 1 );
        } );
        wrong += ( word != with_own( 1 ) );
    } );
    EXPECT_EQ( wrong, 0U     );
    EXPECT_EQ( word , others );
}

// However deep spreads are nested in one that is limited to its caller, only that
// one is counted, and the next one that is not nested is counted again.
TEST_F( CpuSharingShop, SpreadsInsideOneThatRunsAloneAreNotCountedAsSpreads )
{
    set_others( cpus );
    std::uint32_t const        levels{ 20 };
    std::atomic<std::uint32_t> wrong{ 0 }, ended{ 0 };
    // Some levels have three spreads, one after the other. All of them run on
    // this thread alone, so no coroutine is suspended.
    auto const nest
    {
        [ & ]( auto const & self, std::uint32_t const level, std::uint32_t const awaited ) -> void
        {
            auto const piece
            {
                [ &, level, awaited ]( iterations_t const start, iterations_t ) noexcept
                {
                    wrong += ( word != with_own( 0 ) );
                    if ( !start && ( level != levels ) )
                        self( self, level + 1, awaited >> 1 | ( awaited & 1 ) << 3 );
                    wrong += ( word != with_own( 0 ) );
                }
            };
            for ( auto spread{ 0 }; spread < ( ( level % 7 ) ? 1 : 3 ); ++spread )
            {
                if ( awaited & 1 )
                    [ & ]() -> detached { co_await pool.spread_async( 2, piece ); ++ended; }();
                else
                {
                    pool.spread_the_sweat( 2, piece );
                    ++ended;
                }
            }
        }
    };
    for ( auto const awaited : { 0b0000U, 0b1111U, 0b0101U, 0b1010U, 0b0011U } ) // which of the levels, over and over
    {
        ended = 0;
        nest( nest, 0, awaited );
        EXPECT_GT( ended, levels );
        EXPECT_EQ( wrong, 0U     );
        EXPECT_EQ( word , others );
    }
}

// An awaited spread can still run when the one around it has ended.
TEST_F( CpuSharingShop, AnAwaitedSpreadInsideAPieceIsASpreadOfItsOwn )
{
    cpu_sharing const many_cpus{ word, 1000, test_clock }; // so that it gets the worker that it wants
    pool.share_cpus( &many_cpus );
    std::atomic<std::uint32_t> wrong    { 0     };
    std::atomic<bool>          worker_in{ false }, release{ false }, done{ false };
    std::thread::id            starter  ;
    auto const inner
    {
        [ & ]( iterations_t, iterations_t ) noexcept
        {
            if ( std::this_thread::get_id() == starter )
            {
                wrong += !spin_for( [ & ] { return worker_in.load(); } );
                return;
            }
            worker_in = true;
            spin_for( [ & ] { return release.load(); } );
        }
    };
    auto const await_inner{ [ & ]() -> detached { co_await pool.spread_async( 2, inner ); done = true; } };
    pool.spread_the_sweat( 2, [ & ]( iterations_t const start, iterations_t ) noexcept
    {
        if ( start )
            return;
        starter = std::this_thread::get_id();
        await_inner();
        wrong += ( word != others + word_of( 0, { 3, 2 } ) ); // the two threads of the outer one, and a worker
    } );
    EXPECT_EQ( wrong, 0U );
    EXPECT_EQ( word , others + word_of( 0, { 1, 1 } ) );
    release = true;
    ASSERT_TRUE( spin_for( [ & ] { return done.load(); } ) );
    EXPECT_EQ( word, others );
}

// Spreads nested in each other, more of them than the shop has slots. Each one
// with a slot has the one worker that it wants (there are enough CPUs for all).
TEST_F( CpuSharingShop, ASpreadThatFindsNoSlotIsNotCounted )
{
    cpu_sharing const many_cpus{ word, 4000, test_clock };
    pool.share_cpus( &many_cpus );
    auto const                 levels{ 100 + 8 * cpus };
    std::atomic<std::uint32_t> innermost{ 0 }; // the threads that are counted there
    auto const check
    {
        [ & ]
        {
            EXPECT_GT( innermost, 2U     );
            EXPECT_LT( innermost, levels ); // all of them would have a worker each
            EXPECT_EQ( word     , others );
        }
    };
    auto const nest
    {
        [ & ]( auto const & self, std::uint32_t const level ) noexcept -> void
        {
            if ( level == levels )
                innermost = threads_in( word );
            else
                pool.spread_the_sweat( 2, [ & ]( iterations_t const start, iterations_t ) noexcept { if ( !start ) self( self, level + 1 ); } );
        }
    };
    nest( nest, 0 );
    check();

    std::atomic<std::uint32_t> ended{ 0 };
    auto const nest_awaited
    {
        [ & ]( auto const & self, std::uint32_t const level ) -> detached
        {
            if ( level == levels )
                innermost = threads_in( word );
            else
                co_await pool.spread_async( 2, [ &, level ]( iterations_t const start, iterations_t ) noexcept
                {
                    if ( start )
                        return;
                    self( self, level + 1 );
                    spin_for( [ & ] { return innermost != 0; } ); // so that this spread is still open then
                } );
            ++ended;
        }
    };
    innermost = 0;
    nest_awaited( nest_awaited, 0 );
    ASSERT_TRUE( spin_for( [ & ] { return ended == levels + 1; } ) );
    check();
}

TEST_F( CpuSharingShop, OnlySpreadsThatWantWorkersAreCountedAndOnlyWhileShared )
{
    set_others( 1 );
    std::atomic<std::uint32_t> wrong{ 0 };
    auto const not_counted{ [ & ]( iterations_t, iterations_t ) noexcept { wrong += ( word != others ); } };
    pool.spread_the_sweat( 1, not_counted );
    pool.spread_the_sweat( 1, [ & ]( iterations_t, iterations_t ) noexcept // but one inside it is
    {
        pool.spread_the_sweat( 256, [ & ]( iterations_t, iterations_t ) noexcept { wrong += ( word != with_own( workers ) ); } );
    } );
    pool.spread_the_sweat( 256, [ & ]( iterations_t const start, iterations_t ) noexcept
    {
        if ( !start )
            pool.share_cpus( nullptr ); // this spread is still taken off
    } );
    EXPECT_EQ( word, others );
    pool.spread_the_sweat( 256, not_counted );
    EXPECT_EQ( wrong, 0U );
}

TEST_F( CpuSharingShop, NothingStaysCountedAfterTheSpreadsOfManyThreads )
{
    std::atomic<std::uint32_t> uncounted{ 0 };
    std::vector<std::thread> callers;
    for ( std::uint32_t caller{ 0 }; caller < 8; ++caller )
    {
        callers.emplace_back( [ &, caller ]
        {
            for ( std::uint32_t round{ 0 }; round < 300; ++round )
            {
                open_spread other; // of another process
                if ( round % 3 )
                    other.open( shared, static_cast<hardware_concurrency_t>( 1 + round % 5 ), outermost );
                pool.spread_the_sweat( 2 + ( caller + round ) % 60, [ & ]( iterations_t const start, iterations_t ) noexcept
                {
                    uncounted += !spreads_in( word );
                    if ( !start )
                        pool.spread_the_sweat( 8, [ & ]( iterations_t, iterations_t ) noexcept { uncounted += !spreads_in( word ); } );
                } );
            }
        } );
    }
    for ( auto & caller : callers )
        caller.join();
    EXPECT_EQ( uncounted, 0U     );
    EXPECT_EQ( word     , others );
}

//------------------------------------------------------------------------------
} // namespace psi::sweater::generic
//------------------------------------------------------------------------------
