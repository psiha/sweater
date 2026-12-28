////////////////////////////////////////////////////////////////////////////////
///
/// \file machine_load.hpp
/// ----------------------
///
/// How many threads run on the whole machine, whatever program they belong to
/// (Linux, built with PSI_SWEATER_MACHINE_LOAD_LIMIT; see
/// shop::limit_by_machine_load()): the kernel's count of the threads that run
/// or wait for a CPU, from /proc/loadavg. The threads of the program that are
/// not workers of the pool count as others too, except the one that spreads.
///
/// (c) Copyright Domagoj Saric.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
////////////////////////////////////////////////////////////////////////////////
#pragma once

#ifndef __linux__
#   error "PSI_SWEATER_MACHINE_LOAD_LIMIT reads /proc/loadavg: Linux only"
#endif // !Linux
//------------------------------------------------------------------------------
#include "threading/hardware_concurrency.hpp"

#include <atomic>
#include <cstdint>
#include <string_view>
//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

class machine_load
{
public:
    static constexpr char const * loadavg{ "/proc/loadavg" };

    machine_load() noexcept = default;
    machine_load( machine_load const & ) = delete;
    ~machine_load() noexcept;

    /// Limits spreads from now on, but never to fewer threads than the minimum.
    /// False, and no limit, if the count cannot be read or the minimum is 0.
    /// With 0 it may be called while spreads run.
    /// <VAR>cpus</VAR>: those of the machine, as the count is the machine's.
    bool start( std::uint32_t minimum_threads, std::uint32_t cpus, char const * file = loadavg ) noexcept;

    /// Whether a spread that wants this many workers besides its caller can be
    /// limited.
    bool limits( thrd_lite::hardware_concurrency_t const wanted ) const noexcept
    {
        auto const minimum{ minimum_threads_.load( std::memory_order_relaxed ) };
        return minimum && ( wanted >= minimum );
    }

    /// One look serves all spreads for this long: a look is a system call that
    /// takes about a microsecond on a machine with many CPUs.
    static constexpr std::uint64_t nanoseconds_per_look{ 100'000 };

    /// True for one of the threads that ask when the last look is too old. It
    /// has to look(). The others go on with the last result, so that threads
    /// do not wait for each other at the file.
    bool look_is_due( std::uint64_t now_in_nanoseconds ) noexcept;
    /// <VAR>own_threads</VAR>: how many threads of this pool run or wait for a
    /// CPU, the caller included. There is no limit any more after a look that
    /// failed.
    void look( std::uint32_t own_threads ) noexcept;

    /// How many of the workers it wants a spread may have. While the others run
    /// fewer threads than the minimum: all the CPUs that they leave, less the
    /// caller's. The busy workers of this pool do not matter then: one that
    /// runs out of work while the spread runs can still join it. Otherwise:
    /// half of the CPUs that are left by the others and by <VAR>busy</VAR>
    /// threads of this pool (the caller included).
    thrd_lite::hardware_concurrency_t allowed_workers( thrd_lite::hardware_concurrency_t wanted, std::uint32_t busy ) const noexcept;

    /// The count in the text of /proc/loadavg, 0 if it is not there. (The
    /// thread that reads it runs, so a count is never 0.)
    static std::uint32_t parse_running_threads( std::string_view loadavg_text ) noexcept;

private:
    void          stop           ()       noexcept { minimum_threads_.store( 0, std::memory_order_relaxed ); }
    std::uint32_t running_threads() const noexcept; // reads the file

    int                        file_           { -1 };
    std::uint32_t              cpus_           { 0  };
    std::atomic<std::uint32_t> minimum_threads_{ 0  }; // 0: no limit
    std::atomic<std::uint32_t> others_         { 0  }; // threads that are not of this pool, at the last look
    std::atomic<std::uint64_t> next_look_      { 0  };
}; // class machine_load

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
