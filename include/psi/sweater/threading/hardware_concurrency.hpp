////////////////////////////////////////////////////////////////////////////////
///
/// \file hardware_concurrency.hpp
/// ------------------------------
///
/// (c) Copyright Domagoj Saric 2016 - 2021.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
///  See http://www.boost.org for most recent version.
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
#   elif defined(__WINDOWS_PHONE__)
#	    define PSI_SWEATER_MAX_HARDWARE_CONCURRENCY 2
#   else
#	    define PSI_SWEATER_MAX_HARDWARE_CONCURRENCY 0
#   endif // platform
#endif // PSI_SWEATER_MAX_HARDWARE_CONCURRENCY

#include <cstddef>
#include <cstdint>
#include <limits>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

#if defined( __arm__ ) || defined( __aarch64__ ) || defined( __ANDROID__ ) || defined( __APPLE__ )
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
// today is 64.
inline constexpr std::size_t destructive_interference_size
{
#ifdef __aarch64__
    128
#else
     64
#endif
};

hardware_concurrency_t hardware_concurrency_current() noexcept;
hardware_concurrency_t get_hardware_concurrency_max() noexcept;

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

enum class cpu_limit : std::uint8_t
{
    machine,  // no restriction below the machine's CPU count
    affinity, // the affinity mask / cpuset of the process
    quota     // the cgroup CPU quota
};

// What limits the CPUs a process may use, read afresh on each call (unlike
// get_hardware_concurrency_max(), which is computed once).
struct cpu_limits_t
{
    unsigned   machine  { 0 };             // the CPUs of the machine (configured, not just online)
    unsigned   affinity { 0 };             // the CPUs the process may run on; 0: unknown or not expressible as a count
    millicpus  quota    { no_cpu_quota };  // the tightest cgroup CPU quota along the process's own cgroup branch, rounded up to a milli-CPU; no_cpu_quota: none
    millicpus  effective{ no_cpu_quota };  // the smallest of the above that applies (not rounded to whole CPUs)
    cpu_limit  limited_by{ cpu_limit::machine }; // which of the three gave `effective`
};

// The pure combination of the three numbers (0 for affinity, no_cpu_quota for quota: not in place).
cpu_limits_t make_cpu_limits( unsigned machine, unsigned affinity, millicpus quota ) noexcept;
cpu_limits_t read_cpu_limits( cgroup_paths const & = {} ) noexcept;

// The directory of the process's own cgroup in the unified (v2) hierarchy,
// written to `out` NUL terminated. False when the process has no such cgroup
// (or the support for cgroup limits is not built in, PSI_SWEATER_DOCKER_LIMITS).
bool own_cgroup_v2_directory( char * out, std::size_t size, cgroup_paths const & = {} ) noexcept;

extern struct hardware_concurrency_max_t
{
    hardware_concurrency_t const value{ get_hardware_concurrency_max() };
#ifdef __GNUC__
    __attribute__(( pure ))
#endif // GCC&co.
    operator hardware_concurrency_t() const noexcept { return value; }
} const hardware_concurrency_max;


#ifdef __ANDROID__
extern struct slow_thread_signals_t
{
    slow_thread_signals_t() noexcept;
    bool const value;
    __attribute__(( pure )) operator bool() const noexcept { return value; }
} const slow_thread_signals;
#else
bool constexpr slow_thread_signals{ false };
#endif // ANDROID

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
