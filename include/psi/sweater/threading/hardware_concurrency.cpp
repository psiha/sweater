////////////////////////////////////////////////////////////////////////////////
///
/// \file hardware_concurrency.cpp
/// ------------------------------
///
/// (c) Copyright Domagoj Saric 2016 - 2023.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
///  See http://www.boost.org for most recent version.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include "hardware_concurrency.hpp"
//------------------------------------------------------------------------------
#ifdef __ANDROID__
#   include <android/api-level.h>
#   include <unistd.h>
#endif // __ANDROID__
#ifdef __EMSCRIPTEN_PTHREADS__
#   include <emscripten/threading.h>
#endif // __EMSCRIPTEN_PTHREADS__
#ifdef __linux__
#   include <sched.h>
#   include <sys/sysinfo.h>
#   include <unistd.h>

#   include <cerrno>
#   include <cstdlib>
#endif // __linux__

#ifdef _WIN32
#   include <windows.h>

#   include <malloc.h>
#endif // _WIN32
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif // __APPLE__
#include <boost/assert.hpp>

#if PSI_SWEATER_DOCKER_LIMITS
#   include <fcntl.h>
#   include <sys/types.h>
#   include <unistd.h>

#   include <algorithm>
#   include <cstddef>
#   include <cstdio>
#   include <cstdlib>
#   include <cstring>
#   include <charconv>
#   include <limits>
#   include <string_view>
#   include <system_error>
#endif // PSI_SWEATER_DOCKER_LIMITS

#ifdef _MSC_VER
#   include <boost/preprocessor/stringize.hpp> // current MS STL yvals.h no longer provides _STRINGIZE
#   pragma detect_mismatch( "PSI_SWEATER_MAX_HARDWARE_CONCURRENCY", BOOST_PP_STRINGIZE( PSI_SWEATER_MAX_HARDWARE_CONCURRENCY ) )
#endif // _MSC_VER

#include <algorithm>
#include <bit>
#include <cstdint>
#include <memory>
#include <span>
#include <thread>
//------------------------------------------------------------------------------
#ifdef __ANDROID__
// https://android.googlesource.com/platform/bionic/+/HEAD/docs/status.md
__attribute__(( weak )) int get_nprocs     () noexcept { return static_cast< int >( ::sysconf( _SC_NPROCESSORS_ONLN ) ); }
__attribute__(( weak )) int get_nprocs_conf() noexcept { return static_cast< int >( ::sysconf( _SC_NPROCESSORS_CONF ) ); }
#endif // __ANDROID__
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

unsigned count_usable_cpus( std::span<cpu_info const> const cpus ) noexcept
{
    std::uint8_t slowest{ 255 };
    std::uint8_t fastest{   0 };
    for ( auto const & cpu : cpus )
    {
        slowest = std::min( slowest, cpu.efficiency_class );
        fastest = std::max( fastest, cpu.efficiency_class );
    }
    auto const hybrid{ fastest > slowest };
    unsigned usable{ 0 };
    for ( auto const & cpu : cpus )
    {
        auto const parked_for_good{ cpu.parked && hybrid && ( cpu.efficiency_class == slowest ) && cpu.no_shared_cache };
        usable += !( cpu.outside_affinity || cpu.allocated_elsewhere || parked_for_good );
    }
    return usable;
}

#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY != 1

unsigned usable_cpu_count() noexcept
{
#ifdef _WIN32
    // The system calls are given well formed arguments and do not fail: what
    // they report is asserted. The buffers live on the stack, sized by the
    // first call of each pair (which fails with ERROR_INSUFFICIENT_BUFFER).
    auto const process{ ::GetCurrentProcess() };
    ULONG bytes{ 0 };
    BOOST_VERIFY( !::GetSystemCpuSetInformation( nullptr, 0, &bytes, process, 0 ) );
    BOOST_ASSERT( ::GetLastError() == ERROR_INSUFFICIENT_BUFFER );
    auto const cpu_sets{ static_cast<std::byte *>( _alloca( bytes ) ) };
    BOOST_VERIFY( ::GetSystemCpuSetInformation( reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>( cpu_sets ), bytes, &bytes, process, 0 ) );

    // The last level cache groups: the low-power island CPUs belong to none.
    DWORD cache_bytes{ 0 };
    BOOST_VERIFY( !::GetLogicalProcessorInformationEx( RelationCache, nullptr, &cache_bytes ) );
    BOOST_ASSERT( ::GetLastError() == ERROR_INSUFFICIENT_BUFFER );
    auto const caches{ static_cast<std::byte *>( _alloca( cache_bytes ) ) };
    BOOST_VERIFY( ::GetLogicalProcessorInformationEx( RelationCache, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>( caches ), &cache_bytes ) );
    constexpr auto max_groups{ 64 };
    KAFFINITY cache_masks[ max_groups ]{};
    auto any_cache{ false };
    for ( auto it{ caches }; it < caches + cache_bytes; it += reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>( it )->Size )
    {
        auto const & info{ *reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>( it ) };
        if ( ( info.Relationship == RelationCache ) && ( info.Cache.Level == 3 ) )
        {
            BOOST_ASSERT( info.Cache.GroupMask.Group < max_groups );
            cache_masks[ info.Cache.GroupMask.Group ] |= info.Cache.GroupMask.Mask;
            any_cache = true;
        }
    }

    // The affinity mask is per processor group: it is applied only to a
    // process that lives in group 0 alone, as in affinity_cpu_count(). (The
    // call fails when the process spans more groups than the array holds.)
    USHORT groups[ 2 ];
    USHORT group_count{ 2 };
    DWORD_PTR process_mask{ 0 };
    DWORD_PTR system_mask { 0 };
    auto const single_group
    {
        ::GetProcessGroupAffinity( process, &group_count, groups ) && ( group_count == 1 ) && ::GetProcessAffinityMask( process, &process_mask, &system_mask )
    };

    auto const end{ cpu_sets + bytes };
    std::size_t entries{ 0 };
    for ( auto it{ cpu_sets }; it < end; it += reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>( it )->Size )
        entries += ( reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>( it )->Type == CpuSetInformation );
    auto const cpus{ static_cast<cpu_info *>( _alloca( entries * sizeof( cpu_info ) ) ) };
    std::size_t index{ 0 };
    for ( auto it{ cpu_sets }; it < end; it += reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>( it )->Size )
    {
        auto const & entry{ *reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>( it ) };
        if ( entry.Type != CpuSetInformation )
            continue;
        auto const & set{ entry.CpuSet };
        BOOST_ASSERT( set.Group < max_groups );
        std::construct_at
        (
            &cpus[ index++ ],
            cpu_info
            {
                .efficiency_class    = set.EfficiencyClass,
                .parked              = bool( set.Parked ),
                .allocated_elsewhere = set.Allocated && !set.AllocatedToTargetProcess,
                .outside_affinity    = single_group && ( ( set.Group != 0 ) || !( ( process_mask >> set.LogicalProcessorIndex ) & 1 ) ),
                .no_shared_cache     = any_cache && !( ( cache_masks[ set.Group ] >> set.LogicalProcessorIndex ) & 1 )
            }
        );
    }
    return count_usable_cpus( { cpus, entries } );
#elif defined( __APPLE__ )
    // Cores can be switched off (hw.activecpu) while hw.ncpu keeps counting them.
    // The performance and efficiency levels (hw.perflevel*) all run threads, so they need no handling.
    std::int32_t active{ 0 };
    auto size{ sizeof( active ) };
    BOOST_VERIFY( ::sysctlbyname( "hw.activecpu", &active, &size, nullptr, 0 ) == 0 );
    BOOST_ASSERT( active > 0 );
    return static_cast<unsigned>( active );
#else
    return 0;
#endif
}

namespace
{
    // The number of CPUs this process is allowed to run on (its affinity mask /
    // cpuset), or 0 when that cannot be determined or is not restricted in a way
    // that can be expressed as a count (e.g. a Windows process spanning several
    // processor groups). A pool sized from the machine CPU count instead of this
    // number oversubscribes the CPUs it can actually use, e.g. under taskset.
    //
    // On Linux a mask belongs to a thread, not to the process: the one read
    // here is that of the thread group leader (the main thread), which is what
    // taskset and a cpuset give a process at its start and what its other
    // threads inherit. Reading the calling thread's own mask instead would
    // report 1 from a worker bound to a single CPU (see shop::bind_worker()),
    // and a library loaded from such a thread would size its pool from that.
    // A main thread that narrows its own mask after the start is still taken
    // at its word.
    unsigned affinity_cpu_count() noexcept
    {
#   if defined( __linux__ )
        // The mask size is not known up front: grow until the kernel accepts it.
        for ( auto cpus{ std::size_t( 1024 ) }; cpus <= std::size_t( 1 << 20 ); cpus *= 2 )
        {
            auto const set{ CPU_ALLOC( cpus ) };
            auto const bytes{ CPU_ALLOC_SIZE( cpus ) };
            if ( !set )
                return 0;
            auto const result{ ::sched_getaffinity( ::getpid(), bytes, set ) };
            auto const count{ ( result == 0 ) ? static_cast<unsigned>( CPU_COUNT_S( bytes, set ) ) : 0U };
            CPU_FREE( set );
            if ( result == 0 )
                return count;
            if ( errno != EINVAL )
                return 0;
        }
        return 0;
#   elif defined( _WIN32 )
        USHORT groups[ 2 ];
        USHORT group_count{ 2 };
        if
        (
            !::GetProcessGroupAffinity( ::GetCurrentProcess(), &group_count, groups ) ||
            ( group_count != 1 )
        )
            return 0;
        DWORD_PTR process_mask;
        DWORD_PTR system_mask;
        if ( !::GetProcessAffinityMask( ::GetCurrentProcess(), &process_mask, &system_mask ) )
            return 0;
        return static_cast<unsigned>( std::popcount( static_cast<std::uintptr_t>( process_mask ) ) );
#   else
        return 0;
#   endif
    }

    // The CPUs of the machine (configured, not just the ones currently online).
    unsigned machine_cpu_count() noexcept
    {
        return static_cast<unsigned>
        (
#   if defined( __EMSCRIPTEN_PTHREADS__ )
            emscripten_has_threading_support() ? emscripten_num_logical_cores() : 1
#   elif defined( __linux__ )
            // libcpp std::thread::hardware_concurrency() returns the dynamic number of active cores.
            get_nprocs_conf()
#   else
            std::thread::hardware_concurrency()
#   endif
        );
    }

    // Applies the affinity restriction and the unusable CPUs (if any) to a CPU count; never below 1.
    unsigned restrict_to_affinity( unsigned cpus ) noexcept
    {
        auto const affinity{ affinity_cpu_count() };
        if ( affinity != 0 )
            cpus = std::min( cpus, affinity );
        auto const usable{ usable_cpu_count() };
        if ( usable != 0 )
            cpus = std::min( cpus, usable );
        return std::max( cpus, 1U );
    }
} // anonymous namespace

#endif // PSI_SWEATER_MAX_HARDWARE_CONCURRENCY != 1

#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY == 1

hardware_concurrency_t hardware_concurrency_current() noexcept { return 1; }
hardware_concurrency_t get_hardware_concurrency_max() noexcept { return 1; }

#elif PSI_SWEATER_DOCKER_LIMITS

namespace
{
    // Enough for a cgroup mount point plus the deepest cgroup path the kernel
    // will hand out in /proc/self/cgroup.
    auto constexpr path_size{ 512 };

    // Reads at most size-1 bytes and NUL terminates. Returns false if the file
    // does not exist (the normal outcome for the cgroup hierarchy this build is
    // not running under) or cannot be read.
    bool read_text( char const * const file_path, char * const buffer, std::size_t const size ) noexcept
    {
        BOOST_ASSERT( size > 1 );
        auto const fd{ ::open( file_path, O_RDONLY, 0 ) };
        if ( fd == -1 )
            return false;
        auto const bytes_read{ ::read( fd, buffer, size - 1 ) };
        BOOST_VERIFY( ::close( fd ) == 0 );
        if ( bytes_read <= 0 )
            return false;
        buffer[ bytes_read ] = '\0';
        return true;
    }

    // Takes the decimal integer at the front of `text` and leaves what follows
    // it. The kernel writes well-formed numbers into its cgroup files, so a
    // failure to parse one is a bug here, not an input to handle. Independent
    // of the locale and of errno, and it does not allocate.
    std::int64_t take_integer( std::string_view & text ) noexcept
    {
        std::int64_t value{ 0 };
        auto const result{ std::from_chars( text.data(), text.data() + text.size(), value ) };
        BOOST_ASSERT( result.ec == std::errc{} );
        text.remove_prefix( static_cast<std::size_t>( result.ptr - text.data() ) );
        return value;
    }

    // A file holding one integer (the cgroup v1 quota and period), -1 for the
    // v1 "no quota" and when the file does not exist.
    std::int64_t read_integer( char const * const file_path ) noexcept
    {
        char content[ 64 ];
        if ( !read_text( file_path, content, sizeof( content ) ) )
            return -1;
        std::string_view text{ content };
        return take_integer( text );
    }

    // The quota of `quota` microseconds of CPU time per `period` microseconds
    // as milli-CPUs: quota * 1000 / period in integers, rounded UP so that a
    // limit is never understated (1.5 CPUs stay 1500m and any positive quota
    // stays at least 1m). `no_cpu_quota` for "no quota in place" (the v1 -1)
    // and for a quota too large for the type, which limits nothing.
    millicpus millicpus_from_quota( std::int64_t const quota, std::int64_t const period ) noexcept
    {
        if ( quota <= 0 )
            return no_cpu_quota;
        BOOST_ASSERT( period > 0 );
        auto const q{ static_cast<std::uint64_t>( quota  ) };
        auto const p{ static_cast<std::uint64_t>( period ) };
        BOOST_ASSERT( q <= ( std::numeric_limits<std::uint64_t>::max() / 1000 ) - p );
        auto const milli{ ( q * 1000 + ( p - 1 ) ) / p };
        return millicpus( std::min<std::uint64_t>( milli, std::uint32_t( no_cpu_quota ) ) );
    }

    // Docker allows non-whole core quota assignments - use some sort of
    // heurestical rounding: to the nearest whole CPU (halves up), never below
    // 1. Only for a quota that is in place.
    unsigned round_cpus( millicpus const quota ) noexcept
    {
        BOOST_ASSERT( quota != no_cpu_quota );
        auto const milli{ std::uint32_t( quota ) };
        return std::max( milli / 1000 + ( ( milli % 1000 ) >= 500 ), 1U );
    }

    // cgroup v2 cpu.max contents: "$MAX $PERIOD\n", where MAX is the quota in
    // microseconds or the literal "max" for an unconstrained cgroup.
    millicpus millicpus_from_cpu_max( std::string_view text ) noexcept
    {
        if ( text.starts_with( "max" ) )
            return no_cpu_quota;
        auto const quota{ take_integer( text ) };
        BOOST_ASSERT( text.starts_with( ' ' ) );
        text.remove_prefix( 1 );
        return millicpus_from_quota( quota, take_integer( text ) );
    }

    millicpus read_quota_v2( char const * const dir ) noexcept
    {
        char path[ path_size ];
        std::snprintf( path, sizeof( path ), "%s/cpu.max", dir );
        char value_pair[ 128 ];
        if ( !read_text( path, value_pair, sizeof( value_pair ) ) )
            return no_cpu_quota;
        return millicpus_from_cpu_max( value_pair );
    }

    // cgroup v1: the quota/period pair as separate files.
    millicpus read_quota_v1( char const * const dir ) noexcept
    {
        char path[ path_size ];
        std::snprintf( path, sizeof( path ), "%s/cpu.cfs_quota_us", dir );
        auto const quota { read_integer( path ) };
        std::snprintf( path, sizeof( path ), "%s/cpu.cfs_period_us", dir );
        auto const period{ read_integer( path ) };
        return millicpus_from_quota( quota, period );
    }

    // Walks `dir` up to (and including) its first `root_len` characters,
    // returning the most restrictive quota found along the way. Destroys `dir`.
    millicpus scan_branch( char * const dir, std::size_t const root_len, bool const v2 ) noexcept
    {
        auto limit{ no_cpu_quota };
        for ( ;; )
        {
            limit = std::min( limit, v2 ? read_quota_v2( dir ) : read_quota_v1( dir ) );
            if ( std::strlen( dir ) <= root_len )
                return limit;
            auto * const last_separator{ std::strrchr( dir + root_len, '/' ) };
            if ( !last_separator )
                return limit;
            *last_separator = '\0';
        }
    }

    // `cpu` as a whole entry in a comma separated v1 controller list (`cpuset`
    // and `cpuacct` are different controllers and must not match).
    bool has_cpu_controller( char const * entry, char const * const end ) noexcept
    {
        while ( entry < end )
        {
            auto const * entry_end{ std::strchr( entry, ',' ) };
            if ( !entry_end || ( entry_end > end ) )
                entry_end = end;
            if ( ( ( entry_end - entry ) == 3 ) && ( std::strncmp( entry, "cpu", 3 ) == 0 ) )
                return true;
            entry = entry_end + 1;
        }
        return false;
    }

    // The path of the process's own cgroup within the hierarchy, from
    // /proc/self/cgroup: "0::<path>" for the unified hierarchy, or
    // "<id>:<controllers>:<path>" with `cpu` among the controllers for v1.
    // Yields the empty string for the hierarchy root (and when there is no
    // such line) so that concatenation with the mount point cannot produce
    // a "//".
    void self_cgroup( char const * const proc_self_cgroup, bool const v2, char * const out, std::size_t const size ) noexcept
    {
        out[ 0 ] = '\0';
        for ( auto const * line{ proc_self_cgroup }; line && *line; )
        {
            auto const * const eol     { std::strchr( line, '\n' ) };
            auto const * const line_end{ eol ? eol : ( line + std::strlen( line ) ) };
            auto const * const field2  { std::strchr( line, ':' ) };
            auto const * const field3  { ( field2 && ( field2 < line_end ) ) ? std::strchr( field2 + 1, ':' ) : nullptr };
            if ( field3 && ( field3 < line_end ) )
            {
                auto const matches{ v2 ? ( ( field2 + 1 ) == field3 ) : has_cpu_controller( field2 + 1, field3 ) };
                if ( matches )
                {
                    auto const length{ std::min( static_cast<std::size_t>( line_end - field3 - 1 ), size - 1 ) };
                    std::memcpy( out, field3 + 1, length );
                    out[ length ] = '\0';
                    if ( ( length == 1 ) && ( out[ 0 ] == '/' ) ) // the hierarchy root
                        out[ 0 ] = '\0';
                    return;
                }
            }
            line = eol ? ( eol + 1 ) : nullptr;
        }
    }

    // The tightest quota (no_cpu_quota: none), found in the two hierarchies' roots and the process's own cgroup file.
    millicpus get_docker_limit( cgroup_paths const & paths ) noexcept
    {
        // https://bugs.openjdk.java.net/browse/JDK-8146115
        // http://hg.openjdk.java.net/jdk/hs/rev/7f22774a5f42
        // RAM limit /sys/fs/cgroup/memory.limit_in_bytes
        // swap limt /sys/fs/cgroup/memory.memsw.limit_in_bytes
        // https://github.com/moby/moby/issues/20770#issuecomment-1559152307
        //
        // The quota lives in the cgroup the process actually belongs to, which
        // is the hierarchy ROOT only when a cgroup namespace makes it look that
        // way - the usual container case, and the only one reading
        // /sys/fs/cgroup/cpu.max directly ever covered. In a nested cgroup, a
        // cgroupns=host container or a plain systemd scope, the root carries no
        // quota at all (the v2 root does not even have a cpu.max) and the limit
        // has to be looked up along the process's own branch instead. A quota
        // on any ancestor constrains us too, hence the most restrictive one
        // found wins. Both hierarchies are consulted rather than one being
        // picked up front, since a host can present both.
        char proc_self[ 1024 ];
        if ( !read_text( paths.proc_self_cgroup, proc_self, sizeof( proc_self ) ) )
            proc_self[ 0 ] = '\0';

        auto const v2_root_len{ std::strlen( paths.cgroup_v2_root     ) };
        auto const v1_root_len{ std::strlen( paths.cgroup_v1_cpu_root ) };

        char relative_path[ path_size ];
        char dir          [ 2 * path_size ];

        self_cgroup( proc_self, true, relative_path, sizeof( relative_path ) );
        std::snprintf( dir, sizeof( dir ), "%s%s", paths.cgroup_v2_root, relative_path );
        auto const v2_limit{ scan_branch( dir, v2_root_len, true ) };

        self_cgroup( proc_self, false, relative_path, sizeof( relative_path ) );
        std::snprintf( dir, sizeof( dir ), "%s%s", paths.cgroup_v1_cpu_root, relative_path );
        auto const v1_limit{ scan_branch( dir, v1_root_len, false ) };

        return std::min( v2_limit, v1_limit );
    }

    struct docker_quota_t // TODO extract a generalized 'prioritized value wrapper' template
    {
        docker_quota_t() noexcept : value{ get_docker_limit( cgroup_paths{} ) } {}
        millicpus const value;
        __attribute__(( pure )) operator millicpus() const noexcept { return value; }
    } const docker_quota __attribute__(( init_priority( 101 ) ));
} // anonymous namespace

// Computed once, on first use (the pool is sized from it, so it must not change
// under a running process): the CPU count of the machine, restricted to the CPUs
// this process may run on (affinity mask / cpuset) and to the CPU quota of its
// cgroup, never below 1. A mask or quota changed later (taskset -p, a cpuset
// or cpu.max rewritten under the running process) is not followed.
hardware_concurrency_t get_hardware_concurrency_max() noexcept
{
    static auto const value
    {
        []() noexcept
        {
            // Obey docker limits even when someone attempts to create a pool with
            // more threads than allowed by the Docker container but use the number
            // of all CPUs when there is no Docker CPU quota in place.
            auto const machine{ machine_cpu_count() };
            auto const limited{ ( docker_quota != no_cpu_quota ) ? std::min( machine, round_cpus( docker_quota ) ) : machine };
            return static_cast<hardware_concurrency_t>( restrict_to_affinity( limited ) );
        }()
    };
    return value;
}

hardware_concurrency_t hardware_concurrency_current() noexcept
{
    // As in the max getter: a quota above the CPU count does not add CPUs.
    auto const online { static_cast<unsigned>( get_nprocs() ) };
    auto const limited{ ( docker_quota != no_cpu_quota ) ? std::min( online, round_cpus( docker_quota ) ) : online };
    return static_cast<hardware_concurrency_t>( restrict_to_affinity( limited ) );
}

#else // generic/standard impl

// Computed once, on first use (the pool is sized from it, so it must not change
// under a running process): the CPU count of the machine restricted to the CPUs
// this process may run on (affinity mask / cpuset), never below 1.
hardware_concurrency_t get_hardware_concurrency_max() noexcept
{
    static auto const value{ static_cast<hardware_concurrency_t>( restrict_to_affinity( machine_cpu_count() ) ) };
    return value;
}

hardware_concurrency_t hardware_concurrency_current() noexcept
{
    return static_cast<hardware_concurrency_t>
    (
        restrict_to_affinity
        (
            static_cast<unsigned>
            (
#   if defined( __EMSCRIPTEN_PTHREADS__ )
                get_hardware_concurrency_max()
#   elif defined( __linux__ )
                get_nprocs()
#   else
                std::thread::hardware_concurrency()
#   endif
            )
        )
    );
}

#endif // impl

cpu_limits_t make_cpu_limits( unsigned const machine, unsigned const affinity, millicpus const quota, unsigned const usable ) noexcept
{
    cpu_limits_t limits;
    limits.machine   = machine;
    limits.affinity  = affinity;
    limits.usable    = usable;
    limits.quota     = quota;
    limits.effective = millicpus_from_cpus( machine );
    if ( ( usable != 0 ) && ( millicpus_from_cpus( usable ) < limits.effective ) )
    {
        limits.effective  = millicpus_from_cpus( usable );
        limits.limited_by = cpu_limit::unusable;
    }
    if ( ( affinity != 0 ) && ( millicpus_from_cpus( affinity ) < limits.effective ) )
    {
        limits.effective  = millicpus_from_cpus( affinity );
        limits.limited_by = cpu_limit::affinity;
    }
    if ( quota < limits.effective )
    {
        limits.effective  = quota;
        limits.limited_by = cpu_limit::quota;
    }
    return limits;
}

#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY == 1

cpu_limits_t read_cpu_limits( cgroup_paths const & ) noexcept { return make_cpu_limits( 1, 0, no_cpu_quota ); }
bool own_cgroup_v2_directory( char * const, std::size_t const, cgroup_paths const & ) noexcept { return false; }

#else

cpu_limits_t read_cpu_limits( [[ maybe_unused ]] cgroup_paths const & paths ) noexcept
{
#   if PSI_SWEATER_DOCKER_LIMITS
    auto const quota{ get_docker_limit( paths ) };
#   else
    auto const quota{ no_cpu_quota };
#   endif
    return make_cpu_limits( machine_cpu_count(), affinity_cpu_count(), quota, usable_cpu_count() );
}

bool own_cgroup_v2_directory( [[ maybe_unused ]] char * const out, [[ maybe_unused ]] std::size_t const size, [[ maybe_unused ]] cgroup_paths const & paths ) noexcept
{
#   if PSI_SWEATER_DOCKER_LIMITS
    char proc_self[ 1024 ];
    if ( !read_text( paths.proc_self_cgroup, proc_self, sizeof( proc_self ) ) )
        return false;
    if ( ( std::strncmp( proc_self, "0::", 3 ) != 0 ) && !std::strstr( proc_self, "\n0::" ) )
        return false;
    char relative_path[ path_size ];
    self_cgroup( proc_self, true, relative_path, sizeof( relative_path ) );
    return std::snprintf( out, size, "%s%s", paths.cgroup_v2_root, relative_path ) < static_cast<int>( size );
#   else
    return false;
#   endif
}

#endif // PSI_SWEATER_MAX_HARDWARE_CONCURRENCY == 1

// http://clang-developers.42468.n3.nabble.com/Clang-equivalent-to-attribute-init-priority-td4034229.html
// https://gcc.gnu.org/ml/gcc-help/2011-05/msg00221.html
// "can only use 'init_priority' attribute on file-scope definitions of objects of class type"
hardware_concurrency_max_t const hardware_concurrency_max
#ifdef __GNUC__
 __attribute__(( init_priority( 101 ) ))
#endif
;


#ifdef __ANDROID__
slow_thread_signals_t::slow_thread_signals_t() noexcept
    : value{ android_get_device_api_level() < 24 } {} // pre Android 7 Noughat

slow_thread_signals_t const slow_thread_signals __attribute__(( init_priority( 101 ) ));
#endif // ANDROID

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
