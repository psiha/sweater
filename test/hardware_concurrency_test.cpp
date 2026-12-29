////////////////////////////////////////////////////////////////////////////////
//
// The pool size (get_hardware_concurrency_max()) is computed once per process,
// so it can only be observed under a restricted affinity mask by a process
// that starts with that mask: the test re-launches its own executable with the
// mask applied and the child checks the value against the mask size.
//
////////////////////////////////////////////////////////////////////////////////
#include <psi/sweater/threading/hardware_concurrency.hpp>

#include "affinity_relaunch.hpp"

#include <gtest/gtest.h>

#include <limits>
#include <vector>
//------------------------------------------------------------------------------
namespace
{
    using namespace psi::sweater::test;

#if defined( __linux__ ) || defined( _WIN32 )
    bool probe_under_affinity( std::size_t const count )
    {
        return run_under_affinity( count, "HardwareConcurrency.ChildProbe" );
    }
#endif
} // anonymous namespace
//------------------------------------------------------------------------------

TEST( HardwareConcurrency, ChildProbe )
{
    auto const expected{ restricted_cpus() };
    if ( !expected )
        GTEST_SKIP() << "only meaningful when launched by the affinity tests";
    EXPECT_EQ( psi::thrd_lite::get_hardware_concurrency_max(), expected );
    EXPECT_EQ( static_cast<int>( psi::thrd_lite::hardware_concurrency_max ), expected );
    EXPECT_EQ( psi::thrd_lite::hardware_concurrency_current(), expected );
}

#if defined( __linux__ ) || defined( _WIN32 )
TEST( HardwareConcurrency, FollowsAffinityMask )
{
    if ( available_cpu_count() < 3 )
        GTEST_SKIP() << "needs at least 3 allowed CPUs to build a distinguishable mask";
    // A limit other than the mask (a CPU quota, where that support is built
    // in) caps the children too: the mask sizes would not be what they report.
    if ( psi::thrd_lite::get_hardware_concurrency_max() < 3 )
        GTEST_SKIP() << "the process is limited to fewer than 3 CPUs by something other than its mask";
    EXPECT_TRUE( probe_under_affinity( 1 ) );
    EXPECT_TRUE( probe_under_affinity( 2 ) );
    EXPECT_TRUE( probe_under_affinity( 3 ) );
}
#endif

//------------------------------------------------------------------------------
// Which CPUs count as usable, from a described (fake) topology.
//------------------------------------------------------------------------------
namespace
{
    using psi::thrd_lite::cpu_info;
    using psi::thrd_lite::count_usable_cpus;
    using psi::thrd_lite::hardware_concurrency_t;
    using psi::thrd_lite::to_hardware_concurrency;

    // A hybrid part like a 6 P + 8 E + 2 LP-E laptop: the E and LP-E CPUs share the slowest class and the LP-E ones are parked.
    std::vector<cpu_info> hybrid_laptop()
    {
        std::vector<cpu_info> cpus;
        for ( auto i{ 0 }; i <  6; ++i ) cpus.push_back( { .efficiency_class = 1 } );
        for ( auto i{ 0 }; i <  8; ++i ) cpus.push_back( { .efficiency_class = 0 } );
        for ( auto i{ 0 }; i <  2; ++i ) cpus.push_back( { .efficiency_class = 0, .parked = true, .no_shared_cache = true } );
        return cpus;
    }

    unsigned usable( std::vector<cpu_info> const & cpus ) { return count_usable_cpus( cpus ); }
} // anonymous namespace

// More CPUs than the type of the worker indices counts are as many as it can.
TEST( HardwareConcurrency, ALargeMachineCountsAsTheMostThatFits )
{
    constexpr auto most{ std::numeric_limits<hardware_concurrency_t>::max() };
    EXPECT_EQ( to_hardware_concurrency( 1         ), 1    );
    EXPECT_EQ( to_hardware_concurrency( most      ), most );
    EXPECT_EQ( to_hardware_concurrency( most + 1u ), most );
    EXPECT_EQ( to_hardware_concurrency( most + 2u ), most );
}

TEST( UsableCpus, ParkedLowPowerCoresOfAHybridPartAreLeftOut )
{
    EXPECT_EQ( usable( hybrid_laptop() ), 14U );
}

TEST( UsableCpus, ParkedCoresOfAUniformMachineAreCounted )
{
    std::vector<cpu_info> cpus( 8 );
    cpus[ 6 ].parked = cpus[ 7 ].parked = true;
    EXPECT_EQ( usable( cpus ), 8U ) << "ordinary core parking is undone by the OS when load arrives";
}

TEST( UsableCpus, AParkedEfficiencyCoreWithTheSharedCacheIsCounted )
{
    auto cpus{ hybrid_laptop() };
    cpus[ 7 ].parked = true; // an E core parked while idle
    EXPECT_EQ( usable( cpus ), 14U );
}

TEST( UsableCpus, ParkedFastCoresOfAHybridPartAreCounted )
{
    auto cpus{ hybrid_laptop() };
    cpus[ 0 ].parked = true; // a P core parked while idle
    EXPECT_EQ( usable( cpus ), 14U ) << "the parked P core is counted, the two parked LP-E cores are not";
}

TEST( UsableCpus, CpusOutsideTheAffinityOrTakenByAnotherProcessAreLeftOut )
{
    auto cpus{ hybrid_laptop() };
    cpus[ 1 ].outside_affinity    = true;
    cpus[ 2 ].allocated_elsewhere = true;
    EXPECT_EQ( usable( cpus ), 12U );
}

TEST( UsableCpus, NothingDescribedGivesZero )
{
    EXPECT_EQ( count_usable_cpus( {} ), 0U );
}

TEST( UsableCpus, UnusableCpusLimitTheEffectiveCount )
{
    using namespace psi::thrd_lite;
    auto const limits{ make_cpu_limits( 16, 0, no_cpu_quota, 14 ) };
    EXPECT_EQ( limits.effective, millicpus_from_cpus( 14 ) );
    EXPECT_EQ( limits.limited_by, cpu_limit::unusable );
    EXPECT_EQ( make_cpu_limits( 16, 4, no_cpu_quota, 14 ).limited_by, cpu_limit::affinity );
}

TEST( UsableCpus, TheRealMachineReportsAtLeastOneAndNoMoreThanItHas )
{
    auto const limits{ psi::thrd_lite::read_cpu_limits() };
    GTEST_LOG_( INFO ) << "machine " << limits.machine << ", usable " << limits.usable << ", affinity " << limits.affinity << ", pool " << +psi::thrd_lite::get_hardware_concurrency_max();
    if ( limits.usable != 0 )
    {
        EXPECT_LE( limits.usable, limits.machine );
    }
    EXPECT_LE( psi::thrd_lite::get_hardware_concurrency_max(), limits.machine );
    EXPECT_GE( psi::thrd_lite::get_hardware_concurrency_max(), 1 );
    EXPECT_GE( psi::thrd_lite::hardware_concurrency_current(), 1 );
}
