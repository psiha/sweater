////////////////////////////////////////////////////////////////////////////////
/// Copyright (c) Domagoj Saric.
///
///  Use, modification and distribution is subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
////////////////////////////////////////////////////////////////////////////////
#include "cpu_sharing.hpp"

#include <boost/assert.hpp>

#include <algorithm>
#include <limits>
//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

using hardware_concurrency_t = thrd_lite::hardware_concurrency_t;

// Every access to the counts is relaxed: they order nothing else, and a spread
// that reads an older value only gets a somewhat different number of helpers.

namespace
{
    constexpr unsigned helpers_shift{ 32 };

    std::int64_t spreads_in( std::uint64_t const open_spreads ) noexcept { return static_cast<std::uint32_t>( open_spreads ); }
    std::int64_t threads_in( std::uint64_t const open_spreads ) noexcept { return spreads_in( open_spreads ) + static_cast<std::int64_t>( open_spreads >> helpers_shift ); }
} // anonymous namespace

cpu_sharing::cpu_sharing( shared_counts & counts, std::uint32_t const own_entry, std::uint32_t const cpus ) noexcept
    : counts_{ counts }, own_entry_{ own_entry }, cpus_{ cpus }
{
    BOOST_ASSERT( own_entry < max_processes );
    counts.entries[ own_entry ].open_spreads.store( 0, std::memory_order_relaxed ); // what an owner that was killed left
    auto used{ counts.entries_used.load( std::memory_order_relaxed ) };
    while ( ( used <= own_entry ) && !counts.entries_used.compare_exchange_weak( used, own_entry + 1, std::memory_order_relaxed ) ) {}
}

// The caller of the spread included. The division by the spreads that this
// process has open (nested ones are not among them) keeps a process with many
// of them inside its share.
std::int64_t cpu_sharing::threads_for_next_spread() const noexcept
{
    std::int64_t  others { 0 }; // the other processes that have a spread open
    std::int64_t  used   { 0 }; // their threads
    std::uint64_t own    { 0 };
    auto const    entries{ counts_.entries_used.load( std::memory_order_relaxed ) };
    for ( std::uint32_t entry{ 0 }; entry < entries; ++entry )
    {
        auto const open_spreads{ counts_.entries[ entry ].open_spreads.load( std::memory_order_relaxed ) };
        if ( entry == own_entry_ )
            own = open_spreads;
        else if ( open_spreads )
        {
            ++others;
            used += threads_in( open_spreads );
        }
    }
    if ( !others )
        return std::numeric_limits<std::int64_t>::max();
    auto const share{ std::max( cpus_ / ( others + 1 ), cpus_ - used ) };
    return std::max( { std::int64_t{ 1 }, share / ( spreads_in( own ) + 1 ), share - threads_in( own ) } );
}

// A look at an entry is a system call for most programs, and every limited
// spread gets here: it goes on from where the last one stopped and stops at the
// first process that is still there, so that its cost does not grow with the
// number of processes.
void cpu_sharing::clear_ended() noexcept
{
    if ( clearing_.test_and_set( std::memory_order_acquire ) )
        return;
    auto const entries{ counts_.entries_used.load( std::memory_order_relaxed ) };
    for ( std::uint32_t entry{ 0 }; entry < entries; ++entry )
    {
        looked_at_ = ( looked_at_ + 1 ) % entries;
        auto const & open_spreads{ counts_.entries[ looked_at_ ].open_spreads };
        if ( ( looked_at_ == own_entry_ ) || !open_spreads.load( std::memory_order_relaxed ) )
            continue;
        clear_if_ended( looked_at_ );
        if ( open_spreads.load( std::memory_order_relaxed ) )
            break;
    }
    clearing_.clear( std::memory_order_release );
}

hardware_concurrency_t cpu_sharing::allowed_helpers( hardware_concurrency_t const wanted ) noexcept
{
    auto threads{ threads_for_next_spread() };
    if ( threads <= wanted )
    {
        clear_ended();
        threads = threads_for_next_spread();
    }
    return static_cast<hardware_concurrency_t>( std::min<std::int64_t>( wanted, threads - 1 ) );
}

cpu_sharing::counted_spread cpu_sharing::open( hardware_concurrency_t const helpers, bool const nested ) noexcept
{
    counted_spread const spread{ &counts_.entries[ own_entry_ ].open_spreads, ( std::uint64_t{ helpers } << helpers_shift ) + !nested };
    if ( spread.count )
        spread.p_open_spreads->fetch_add( spread.count, std::memory_order_relaxed );
    return spread;
}

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
