////////////////////////////////////////////////////////////////////////////////
///
/// \file hardware_concurrency.hpp
/// ------------------------------
///
/// (c) Copyright Domagoj Saric 2016 - 2021.
///
/// SPDX-License-Identifier: MIT
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
#include "../detail/config.hpp"
#ifndef PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
#   if defined( __EMSCRIPTEN__ ) && !defined( __EMSCRIPTEN_PTHREADS__ )
#       define PSI_SWEATER_MAX_HARDWARE_CONCURRENCY 1
#   elif defined( __ANDROID__ )
#       if defined( __aarch64__ )
#           define PSI_SWEATER_MAX_HARDWARE_CONCURRENCY 12 // Meizu PRO 6 10 cores
#       elif defined( __arm__ )
#           define PSI_SWEATER_MAX_HARDWARE_CONCURRENCY 8 // octa-low-v8-cores running as 32bit
#       else // x86 or MIPS
#           define PSI_SWEATER_MAX_HARDWARE_CONCURRENCY 4
#       endif // arch
#   elif defined( __APPLE__ )
#       include <TargetConditionals.h>
#       if defined( __aarch64__ ) && defined( __ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__ ) && !TARGET_OS_SIMULATOR
#           define PSI_SWEATER_MAX_HARDWARE_CONCURRENCY 24 // M2 Ultra running native iOS app via Catalyst
#       elif defined( __arm__ )
#           define PSI_SWEATER_MAX_HARDWARE_CONCURRENCY 2
#       else
#          define PSI_SWEATER_MAX_HARDWARE_CONCURRENCY 0 // desktop or simulator
#       endif // arch
#   else
#	    define PSI_SWEATER_MAX_HARDWARE_CONCURRENCY 0
#   endif // platform
#endif // PSI_SWEATER_MAX_HARDWARE_CONCURRENCY

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

// Windows uses 16 bits on every architecture. MSVC and clang-cl, which define
// different architecture macros, then agree on the type, and ARM64EC objects
// agree with the x64 objects they can link with.
#if ( defined( __arm__ ) || defined( __aarch64__ ) || defined( __ANDROID__ ) || defined( __APPLE__ ) ) && !defined( _WIN32 )
using hardware_concurrency_t = std::uint8_t;
#else
using hardware_concurrency_t = std::uint16_t; // e.g. Intel MIC
#endif

// False-sharing (destructive-interference) granularity, for padding hot
// cross-thread data apart. Deliberately NOT std::hardware_destructive_
// interference_size: libc++ long shipped none at all and GCC's value is a
// -mtune-dependent guess (up to 256 on AArch64) that its own documentation
// warns against using in headers/ABI. Apple Silicon's is genuinely 128
// (sysctl hw.cachelinesize; the L2 prefetches line pairs) and 128 is the
// safe upper bound for other big AArch64 cores too; everything else common
// today is 64. ARM64EC takes the x86-64 value because x64 and ARM64EC object
// files can link into one binary and have to agree on type layouts.
inline constexpr std::size_t destructive_interference_size
{
#if defined( __aarch64__ ) || defined( _M_ARM64 )
    128
#else
     64
#endif
};

// A CPU count in the type of the pool's worker indices, at most its largest value
// (cutting off the upper bits would make no CPUs of 256 where the type has 8 bits).
constexpr hardware_concurrency_t to_hardware_concurrency( unsigned const cpus ) noexcept
{
    return static_cast<hardware_concurrency_t>( std::min<unsigned>( cpus, std::numeric_limits<hardware_concurrency_t>::max() ) );
}

// Where the cgroup limits are read from (the defaults are the real system's).
struct cgroup_paths
{
    char const * proc_self_cgroup { "/proc/self/cgroup"   };
    char const * cgroup_v2_root   { "/sys/fs/cgroup"      };
    char const * cgroup_v1_cpu_root{ "/sys/fs/cgroup/cpu" };
};

// A CPU count in thousandths of a CPU (1500: one and a half CPUs). Plain
// integer comparison orders it, so the tightest of several limits is std::min.
enum class millicpus : std::uint32_t {};

// "No quota in place": the largest value, so that it never wins a std::min.
inline constexpr millicpus no_cpu_quota{ std::numeric_limits<std::uint32_t>::max() };

// Whole CPUs as milli-CPUs (saturating at the largest value below no_cpu_quota).
constexpr millicpus millicpus_from_cpus( unsigned const cpus ) noexcept
{
    constexpr auto max_cpus{ std::uint32_t( no_cpu_quota ) / 1000 };
    return millicpus( ( cpus < max_cpus ) ? cpus * 1000 : max_cpus * 1000 );
}

// What the operating system says about one logical CPU of the machine, as far
// as it decides whether the pool's workers will ever run on it.
struct cpu_info
{
    std::uint8_t efficiency_class    { 0 };     // higher is faster; every CPU of a machine without hybrid cores has the same value
    bool         parked              { false }; // the OS has switched the core off for now
    bool         allocated_elsewhere { false }; // reserved for another process alone
    bool         outside_affinity    { false }; // not in this process's affinity mask
    bool         no_shared_cache     { false }; // outside every last level cache's group of CPUs, while other CPUs have one
};

// How many of the described CPUs will run the workers of this process. A CPU
// does not count when it is outside the affinity mask or reserved for another
// process. A parked CPU does not count either when it is a low-power island
// CPU: on a hybrid machine (CPUs of more than one efficiency class), of the
// slowest class, and without the last level cache the other CPUs share. That
// matches the 2 LP-E cores of Intel hybrid parts, which Windows parks for good
// and never gives ordinary threads. Any other parked CPU is ordinary core
// parking: the OS wakes it as soon as load arrives, so it is counted. (The
// slowest class alone is not enough: an idle E core is parked for a moment
// too, and is in the same class.)
// TODO: a hybrid machine without such an island can still park CPUs of any
//       class when idle, and those are counted, as they come back under load.
//       A pool on an idle laptop in a power-saving plan can then be larger than
//       the cores that run it. Telling "parked for good" from "parked while
//       idle" for those needs a second look some time after the process has
//       started, which costs a delay or a thread at start-up.
unsigned count_usable_cpus( std::span<cpu_info const> cpus ) noexcept;

// The CPUs this process can use according to the operating system's own
// topology information (Windows: CPU sets and the process affinity; macOS:
// the active CPU count). 0 when there is nothing to add to the machine count
// (Linux: the affinity mask and cpuset already exclude offline, isolated and
// cpuset-removed CPUs) or when the information cannot be read.
unsigned usable_cpu_count() noexcept;

enum class cpu_limit : std::uint8_t
{
    machine,  // no restriction below the machine's CPU count
    unusable, // CPUs that are parked for good or reserved elsewhere
    affinity, // the affinity mask / cpuset of the process
    quota     // the cgroup CPU quota
};

// What limits the CPUs a process may use, read afresh on each call (unlike
// get_hardware_concurrency_max(), which is computed once).
struct cpu_limits_t
{
    unsigned   machine  { 0 };             // the CPUs of the machine (configured, not just online)
    unsigned   affinity { 0 };             // the CPUs the process may run on; 0: unknown or not expressible as a count
    unsigned   usable   { 0 };             // the CPUs the OS will run threads of this process on (see usable_cpu_count()); 0: unknown
    millicpus  quota    { no_cpu_quota };  // the tightest cgroup CPU quota along the process's own cgroup branch, rounded up to a milli-CPU; no_cpu_quota: none
    millicpus  effective{ no_cpu_quota };  // the smallest of the above that applies (not rounded to whole CPUs)
    cpu_limit  limited_by{ cpu_limit::machine }; // which of the limits gave `effective`
};

// The pure combination of the numbers (0 for affinity and usable, no_cpu_quota for quota: not in place).
cpu_limits_t make_cpu_limits( unsigned machine, unsigned affinity, millicpus quota, unsigned usable = 0 ) noexcept;
cpu_limits_t read_cpu_limits( cgroup_paths const & = {} ) noexcept;

// The whole CPUs that these limits leave to this process: the CPU count of the
// machine, restricted to the CPUs the process may run on (affinity mask /
// cpuset) and to the CPU quota of its cgroup, never below 1.
hardware_concurrency_t hardware_concurrency_current( cgroup_paths const & = {} ) noexcept;
// The same, computed once, on first use: the pool is sized from it, so it must
// not change under a running process. A mask or quota changed later (taskset -p,
// a cpuset or cpu.max rewritten) is not followed.
hardware_concurrency_t get_hardware_concurrency_max() noexcept;

// The directory of the process's own cgroup in the unified (v2) hierarchy,
// written to `out` NUL terminated. False when the process has no such cgroup
// (or the CMake option PSI_SWEATER_DOCKER_LIMITS is off).
bool own_cgroup_v2_directory( char * out, std::size_t size, cgroup_paths const & = {} ) noexcept;

extern struct hardware_concurrency_max_t
{
    hardware_concurrency_t const value{ get_hardware_concurrency_max() };
#ifdef __GNUC__
    __attribute__(( pure ))
#endif // GCC&co.
    operator hardware_concurrency_t() const noexcept { return value; }
} const hardware_concurrency_max;

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
