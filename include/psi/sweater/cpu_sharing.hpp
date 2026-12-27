////////////////////////////////////////////////////////////////////////////////
///
/// \file cpu_sharing.hpp
/// ---------------------
///
/// Several processes on one machine that each have a pool and may run on the
/// same CPUs. Every process publishes how many threads its spreads use, and a
/// new spread gets the threads that the other processes leave, or an equal
/// share of the CPUs if that is more (see shop::share_cpus()). While no other
/// process has a spread open there is no limit.
///
/// The caller of a spread always runs, so no spread waits for CPUs, and a
/// spread that has started keeps its helpers: a process shrinks to its share
/// with its next spread. Fired items and long tasks are not counted.
///
/// Spreads nested in others are limited one by one, so together they can use
/// more than the share, but never more than the threads of the pool.
///
/// Copyright (c) Domagoj Saric.
///
///  Use, modification and distribution is subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
////////////////////////////////////////////////////////////////////////////////
#pragma once
//------------------------------------------------------------------------------
#include "threading/hardware_concurrency.hpp"

#include <atomic>
#include <cstdint>
//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

class cpu_sharing
{
public:
    static constexpr std::uint32_t max_processes{ 128 };

    /// What the program places in memory that all the processes map. Memory
    /// filled with zeros is a valid initial state.
    struct shared_counts
    {
        /// The open spreads of one process: their number in the lower 32 bits,
        /// the number of helpers they may have in the upper ones.
        struct alignas( thrd_lite::destructive_interference_size ) entry { std::atomic<std::uint64_t> open_spreads; };

        std::atomic<std::uint32_t> entries_used; // the entries from this one on never had an owner
        entry                      entries[ max_processes ];
    }; // struct shared_counts
    static_assert( std::atomic<std::uint64_t>::is_always_lock_free && std::atomic<std::uint32_t>::is_always_lock_free, "the counts are shared between processes" );

    /// \pre The process owns the entry <VAR>own_entry</VAR> already here and for
    /// as long as the object exists. Low entries are the better ones: a spread
    /// reads every entry up to the highest that ever had an owner.
    /// <VAR>cpus</VAR>: the CPUs to share.
    cpu_sharing( shared_counts &, std::uint32_t own_entry, std::uint32_t cpus ) noexcept;
    cpu_sharing( cpu_sharing const & ) = delete;

    /// How many of the helpers it wants a spread that starts now may have.
    thrd_lite::hardware_concurrency_t allowed_helpers( thrd_lite::hardware_concurrency_t wanted ) noexcept;

    /// What a spread added to the entry of its process, until close().
    struct counted_spread
    {
        void close() const noexcept { if ( count ) p_open_spreads->fetch_sub( count, std::memory_order_relaxed ); }

        std::atomic<std::uint64_t> * p_open_spreads{ nullptr };
        std::uint64_t                count         { 0       };
    }; // struct counted_spread
    /// The caller of a nested spread is already counted as a thread of the
    /// spread around it, so a nested spread adds only its helpers.
    counted_spread open( thrd_lite::hardware_concurrency_t helpers, bool nested ) noexcept;

protected:
    ~cpu_sharing() = default;

    /// If the process that owned the entry has ended: sets its open_spreads to
    /// zero while no new process can become the owner (whose count could
    /// otherwise be lost). Called on one thread at a time and never for the own
    /// entry. A file lock per entry that the owner holds for as long as it lives
    /// will do: whoever gets the lock knows that the owner has ended, and keeps
    /// new owners out until it lets go.
    virtual void clear_if_ended( std::uint32_t entry ) noexcept = 0;

private:
    std::int64_t threads_for_next_spread() const noexcept;
    void         clear_ended            ()       noexcept;

    shared_counts &       counts_   ;
    std::uint32_t   const own_entry_;
    std::uint32_t   const cpus_     ;
    std::uint32_t         looked_at_{ 0 }; // the entry that clear_ended() looked at last
    std::atomic_flag      clearing_ ;
}; // class cpu_sharing

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
