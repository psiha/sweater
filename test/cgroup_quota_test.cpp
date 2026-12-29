////////////////////////////////////////////////////////////////////////////////
//
// The cgroup CPU quota parsing is pure text processing: it is tested with
// literal inputs, without a real cgroup. The implementation file is compiled
// into this executable with the cgroup support enabled, whatever the option
// PSI_SWEATER_DOCKER_LIMITS says for the library.
//
////////////////////////////////////////////////////////////////////////////////
#ifndef PSI_SWEATER_DOCKER_LIMITS
#   define PSI_SWEATER_DOCKER_LIMITS 1
#endif
#include <psi/sweater/threading/hardware_concurrency.cpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <filesystem>
#include <string>
#include <string_view>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{

namespace
{
    constexpr millicpus m( std::uint32_t const value ) noexcept { return millicpus( value ); }
}

TEST( CgroupQuota, CpuMax )
{
    EXPECT_EQ( millicpus_from_cpu_max( "max 100000\n"    ), no_cpu_quota ); // unconstrained
    EXPECT_EQ( millicpus_from_cpu_max( "100000 100000\n" ), m( 1000 ) );
    EXPECT_EQ( millicpus_from_cpu_max( "200000 100000\n" ), m( 2000 ) );
    EXPECT_EQ( millicpus_from_cpu_max( "150000 100000\n" ), m( 1500 ) );
    EXPECT_EQ( millicpus_from_cpu_max( "25000 100000\n"  ), m(  250 ) );
    EXPECT_EQ( millicpus_from_cpu_max( "50000 100000\n"  ), m(  500 ) );
    EXPECT_EQ( millicpus_from_cpu_max( "800000 100000"    ), m( 8000 ) ) << "without the newline";
}

TEST( CgroupQuota, QuotaPeriodPair )
{
    EXPECT_EQ( millicpus_from_quota( -1    , 100000 ), no_cpu_quota ); // v1: -1 means unconstrained
    EXPECT_EQ( millicpus_from_quota( 400000, 100000 ), m( 4000 ) );
    EXPECT_EQ( millicpus_from_quota( 1000  , 100000 ), m(   10 ) );
    EXPECT_EQ( millicpus_from_quota( 100000, 100000 ), m( 1000 ) );
    EXPECT_EQ( millicpus_from_quota( 150000,  50000 ), m( 3000 ) ) << "the period is not always 100 ms";
}

TEST( CgroupQuota, MilliCpusAreRoundedUp )
{
    EXPECT_EQ( millicpus_from_quota( 1    , 100000 ), m(    1 ) ) << "a tiny quota stays at least 1m";
    EXPECT_EQ( millicpus_from_quota( 100  , 100000 ), m(    1 ) ) << "exactly 1m";
    EXPECT_EQ( millicpus_from_quota( 101  , 100000 ), m(    2 ) );
    EXPECT_EQ( millicpus_from_quota( 33333, 100000 ), m(  334 ) ) << "a third of a CPU: 333.33m rounds up";
    EXPECT_EQ( millicpus_from_quota( 99999, 100000 ), m( 1000 ) );
}

TEST( CgroupQuota, HugeQuotas )
{
    EXPECT_EQ( millicpus_from_quota( 6400000, 100000 ), m( 64000 ) );
    EXPECT_EQ( millicpus_from_quota( std::int64_t( 100000 ) * 4294967, 100000 ), m( 4294967000u ) ) << "the largest whole-CPU quota the type can hold";
    EXPECT_EQ( millicpus_from_quota( std::int64_t( 100000 ) * 4294968, 100000 ), no_cpu_quota ) << "a quota this large limits nothing";
}

TEST( CgroupQuota, WholeCpusAreRoundedToNearest )
{
    // The count the pool is sized from: the nearest whole CPU, halves up, never below 1.
    EXPECT_EQ( round_cpus( m(    1 ) ), 1u ); // never below one CPU
    EXPECT_EQ( round_cpus( m(  500 ) ), 1u );
    EXPECT_EQ( round_cpus( m( 1000 ) ), 1u );
    EXPECT_EQ( round_cpus( m( 1499 ) ), 1u );
    EXPECT_EQ( round_cpus( m( 1500 ) ), 2u ); // fractional quotas are rounded
    EXPECT_EQ( round_cpus( m( 2000 ) ), 2u );
    EXPECT_EQ( round_cpus( m( 8000 ) ), 8u );
    EXPECT_EQ( round_cpus( millicpus_from_cpu_max( "150000 100000\n" ) ), 2u );
    EXPECT_EQ( round_cpus( millicpus_from_cpu_max( "50000 100000\n"  ) ), 1u );
    EXPECT_EQ( round_cpus( m( 4294966000u ) ), 4294966u );
}

TEST( CgroupQuota, NoQuotaOrdersLast )
{
    EXPECT_EQ( std::min( no_cpu_quota, m( 250 ) ), m( 250 ) );
    EXPECT_EQ( std::min( m( 1500 ), m( 250 ) ), m( 250 ) );
    EXPECT_EQ( millicpus_from_cpus( 4 ), m( 4000 ) );
    EXPECT_LT( millicpus_from_cpus( std::numeric_limits<unsigned>::max() ), no_cpu_quota );
}

TEST( CpuLimits, CombinesTheSmallestThatApplies )
{
    auto const none{ make_cpu_limits( 8, 0, no_cpu_quota ) };
    EXPECT_EQ( none.effective, m( 8000 ) );
    EXPECT_EQ( none.limited_by, cpu_limit::machine );

    auto const pinned{ make_cpu_limits( 8, 3, no_cpu_quota ) };
    EXPECT_EQ( pinned.effective, m( 3000 ) );
    EXPECT_EQ( pinned.limited_by, cpu_limit::affinity );

    auto const quota{ make_cpu_limits( 8, 0, m( 1500 ) ) };
    EXPECT_EQ( quota.effective, m( 1500 ) );
    EXPECT_EQ( quota.limited_by, cpu_limit::quota );

    auto const small{ make_cpu_limits( 8, 0, m( 250 ) ) };
    EXPECT_EQ( small.effective, m( 250 ) );
    EXPECT_EQ( small.limited_by, cpu_limit::quota );

    auto const both{ make_cpu_limits( 8, 2, m( 4000 ) ) };
    EXPECT_EQ( both.effective, m( 2000 ) ) << "the affinity is tighter than the quota";
    EXPECT_EQ( both.limited_by, cpu_limit::affinity );

    auto const wide{ make_cpu_limits( 4, 0, m( 16000 ) ) };
    EXPECT_EQ( wide.effective, m( 4000 ) ) << "a quota above the CPU count adds no CPUs";
    EXPECT_EQ( wide.limited_by, cpu_limit::machine );

    auto const equal{ make_cpu_limits( 4, 0, m( 4000 ) ) };
    EXPECT_EQ( equal.limited_by, cpu_limit::machine ) << "a tie goes to the broader cause";
}

namespace
{
    namespace fs = std::filesystem;

    // A fake /proc/self/cgroup and cgroup v2 hierarchy under a relative directory.
    struct fake_cgroups
    {
        fs::path const root{ "sweater_fake_cgroups" };
        std::string const proc_file{ ( root / "proc_self_cgroup" ).generic_string() };
        std::string const v2_root  { ( root / "v2"               ).generic_string() };
        std::string const v1_root  { ( root / "v1_cpu"           ).generic_string() };

        fake_cgroups() { fs::remove_all( root ); fs::create_directories( root / "v2" ); fs::create_directories( root / "v1_cpu" ); }
        ~fake_cgroups() { fs::remove_all( root ); }

        static void write( fs::path const & file, std::string_view const text )
        {
            fs::create_directories( file.parent_path() );
            auto * const handle{ std::fopen( file.string().c_str(), "wb" ) };
            std::fwrite( text.data(), 1, text.size(), handle );
            std::fclose( handle );
        }
        void own( std::string_view const line ) const { write( proc_file, line ); }
        void v2( std::string_view const relative, std::string_view const text ) const { write( fs::path{ v2_root } / relative, text ); }
        void v1( std::string_view const relative, std::string_view const text ) const { write( fs::path{ v1_root } / relative, text ); }
        cgroup_paths paths() const { return { proc_file.c_str(), v2_root.c_str(), v1_root.c_str() }; }
    };
}

TEST( CpuLimits, ReadsTheTightestQuotaAlongTheOwnBranch )
{
    fake_cgroups const cgroups;
    cgroups.own( "0::/pod/ctr\n" );
    cgroups.v2( "pod/ctr/cpu.max", "max 100000\n" );
    cgroups.v2( "pod/cpu.max"    , "150000 100000\n" );
    auto const limits{ read_cpu_limits( cgroups.paths() ) };
    EXPECT_EQ( limits.quota, m( 1500 ) ) << "a parent's quota counts when the container's own is unlimited";
    EXPECT_GT( limits.machine, 0u );
    cgroups.v2( "pod/ctr/cpu.max", "25000 100000\n" );
    EXPECT_EQ( read_cpu_limits( cgroups.paths() ).quota, m( 250 ) );
    EXPECT_EQ( read_cpu_limits( cgroups.paths() ).limited_by, cpu_limit::quota );
    cgroups.v2( "pod/ctr/cpu.max", "100000 100000\n" );
    cgroups.v2( "pod/cpu.max"    , "max 100000\n" );
    EXPECT_EQ( read_cpu_limits( cgroups.paths() ).quota, m( 1000 ) );
    cgroups.v2( "pod/ctr/cpu.max", "1000000000000 100000\n" );
    EXPECT_EQ( read_cpu_limits( cgroups.paths() ).quota, no_cpu_quota ) << "a huge quota limits nothing";
}

TEST( CpuLimits, TheCurrentCountFollowsAChangedQuota )
{
    fake_cgroups const cgroups;
    cgroups.own( "0::/ctr\n" );
    cgroups.v2( "ctr/cpu.max", "100000 100000\n" );
    EXPECT_EQ( hardware_concurrency_current( cgroups.paths() ), 1 );
    cgroups.v2( "ctr/cpu.max", "max 100000\n" );
    auto const without_quota{ hardware_concurrency_current( cgroups.paths() ) };
    EXPECT_EQ( without_quota, to_hardware_concurrency( round_cpus( make_cpu_limits( machine_cpu_count(), affinity_cpu_count(), no_cpu_quota ).effective ) ) );
    cgroups.v2( "ctr/cpu.max", "160000 100000\n" );
    EXPECT_EQ( hardware_concurrency_current( cgroups.paths() ), std::min<int>( without_quota, 2 ) );
}

TEST( CpuLimits, ReadsCgroupV1 )
{
    fake_cgroups const cgroups;
    cgroups.own( "4:cpu,cpuacct:/pod/ctr\n3:cpuset:/other\n" );
    cgroups.v1( "pod/ctr/cpu.cfs_quota_us" , "150000\n" );
    cgroups.v1( "pod/ctr/cpu.cfs_period_us", "100000\n" );
    EXPECT_EQ( read_cpu_limits( cgroups.paths() ).quota, m( 1500 ) );
    cgroups.v1( "pod/ctr/cpu.cfs_quota_us", "-1\n" );
    EXPECT_EQ( read_cpu_limits( cgroups.paths() ).quota, no_cpu_quota ) << "v1: -1 means no quota";
    cgroups.v1( "pod/cpu.cfs_quota_us" , "25000\n" );
    cgroups.v1( "pod/cpu.cfs_period_us", "100000\n" );
    EXPECT_EQ( read_cpu_limits( cgroups.paths() ).quota, m( 250 ) ) << "a parent's quota counts";
}

TEST( CpuLimits, TheTighterOfBothHierarchiesWins )
{
    fake_cgroups const cgroups;
    cgroups.own( "4:cpu,cpuacct:/ctr\n0::/ctr\n" );
    cgroups.v2( "ctr/cpu.max", "300000 100000\n" );
    cgroups.v1( "ctr/cpu.cfs_quota_us" , "50000\n" );
    cgroups.v1( "ctr/cpu.cfs_period_us", "100000\n" );
    EXPECT_EQ( read_cpu_limits( cgroups.paths() ).quota, m( 500 ) );
    cgroups.v1( "ctr/cpu.cfs_quota_us", "-1\n" );
    EXPECT_EQ( read_cpu_limits( cgroups.paths() ).quota, m( 3000 ) );
}

// The file has a line with the whole path for every cgroup v1 hierarchy, and a
// path can be as long as the system's longest.
TEST( CpuLimits, LongPathsAndManyHierarchies )
{
    fake_cgroups const cgroups;
    std::string const other_lines{ [] {
        std::string lines;
        for ( int hierarchy{ 13 }; hierarchy > 1; --hierarchy )
            lines += std::to_string( hierarchy ) + ":controller" + std::to_string( hierarchy ) + ":/" + std::string( 200, 'x' ) + '\n';
        return lines;
    }() };
    char directory[ 4096 ];

    cgroups.own( other_lines + "0::/pod/ctr\n" );
    cgroups.v2( "pod/ctr/cpu.max", "200000 100000\n" );
    EXPECT_EQ( read_cpu_limits( cgroups.paths() ).quota, m( 2000 ) );
    ASSERT_TRUE( own_cgroup_v2_directory( directory, sizeof( directory ), cgroups.paths() ) );
    EXPECT_EQ( std::string_view{ directory }, cgroups.v2_root + "/pod/ctr" );

    cgroups.own( other_lines + "1:cpu,cpuacct:/pod/ctr\n" );
    cgroups.v1( "pod/ctr/cpu.cfs_quota_us" , "150000\n" );
    cgroups.v1( "pod/ctr/cpu.cfs_period_us", "100000\n" );
    EXPECT_EQ( read_cpu_limits( cgroups.paths() ).quota, m( 1500 ) );

    std::string deep{ "pod" };
    while ( deep.size() < 900 )
        deep += '/' + std::string( 50, 'p' );
    cgroups.own( "0::/" + deep + '\n' );
    cgroups.v2( deep + "/cpu.max", "50000 100000\n" );
    EXPECT_EQ( read_cpu_limits( cgroups.paths() ).quota, m( 500 ) );

    cgroups.own( "1:cpu:/" + deep + '\n' );
    cgroups.v1( deep + "/cpu.cfs_quota_us" , "25000\n"  );
    cgroups.v1( deep + "/cpu.cfs_period_us", "100000\n" );
    EXPECT_EQ( read_cpu_limits( cgroups.paths() ).quota, m( 250 ) );
}

TEST( CpuLimits, NoQuotaFilesMeanNoQuota )
{
    fake_cgroups const cgroups;
    cgroups.own( "0::/\n" );
    auto const limits{ read_cpu_limits( cgroups.paths() ) };
    EXPECT_EQ( limits.quota, no_cpu_quota );
    EXPECT_NE( limits.limited_by, cpu_limit::quota );
    cgroups.v2( "cpu.max", "max 100000\n" );
    EXPECT_EQ( read_cpu_limits( cgroups.paths() ).quota, no_cpu_quota ) << "\"max\" is no quota";
}

TEST( CpuLimits, OwnCgroupDirectory )
{
    fake_cgroups const cgroups;
    char directory[ 256 ];
    cgroups.own( "12:cpu,cpuacct:/old\n0::/pod/ctr\n" );
    ASSERT_TRUE( own_cgroup_v2_directory( directory, sizeof( directory ), cgroups.paths() ) );
    EXPECT_EQ( std::string_view{ directory }, cgroups.v2_root + "/pod/ctr" );
    cgroups.own( "0::/\n" );
    ASSERT_TRUE( own_cgroup_v2_directory( directory, sizeof( directory ), cgroups.paths() ) );
    EXPECT_EQ( std::string_view{ directory }, cgroups.v2_root ) << "the hierarchy root has no path to add";
    cgroups.own( "12:cpu,cpuacct:/old\n" );
    EXPECT_FALSE( own_cgroup_v2_directory( directory, sizeof( directory ), cgroups.paths() ) ) << "a v1-only process has none";
}

} // namespace psi::thrd_lite
