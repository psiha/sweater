////////////////////////////////////////////////////////////////////////////////
/// (c) Copyright Domagoj Saric.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
////////////////////////////////////////////////////////////////////////////////
#include "cpu_sharing.hpp"

#include <algorithm>
#include <chrono>
//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

namespace
{
    // From the highest bit down: the period (16 bits), the threads and the
    // spreads that were counted in it, and those of the period before (12 bits
    // each). A process that was killed can leave a count that looks current
    // again when nobody touched the word for exactly 2^16 periods (18 hours):
    // it limits the others for two more periods.
    constexpr unsigned      field_bits{ 12 };
    constexpr std::uint32_t most      { ( 1U << field_bits ) - 1 };

    struct counts
    {
        std::uint32_t threads;
        std::uint32_t spreads;
    }; // struct counts

    struct fields
    {
        explicit fields( std::uint64_t const word ) noexcept : period{ static_cast<std::uint16_t>( word >> 48 ) }, current{ at( word, 24 ) }, previous{ at( word, 0 ) } {}

        operator std::uint64_t() const noexcept { return ( std::uint64_t{ period } << 48 ) | ( bits( current ) << 24 ) | bits( previous ); }

        static counts at( std::uint64_t const word, unsigned const shift ) noexcept
        {
            return { static_cast<std::uint32_t>( word >> ( shift + field_bits ) ) & most, static_cast<std::uint32_t>( word >> shift ) & most };
        }
        static std::uint64_t bits( counts const & sums ) noexcept { return ( std::uint64_t{ sums.threads } << field_bits ) | sums.spreads; }

        std::uint16_t period  ;
        counts        current ;
        counts        previous;
    }; // struct fields
} // anonymous namespace

std::uint64_t cpu_sharing::seconds() noexcept
{
    return static_cast<std::uint64_t>( std::chrono::duration_cast<std::chrono::seconds>( std::chrono::steady_clock::now().time_since_epoch() ).count() );
}

thrd_lite::hardware_concurrency_t cpu_sharing::open_spread::open( cpu_sharing const & sharing, thrd_lite::hardware_concurrency_t const wanted, spread_kind const kind ) noexcept
{
    std::uint32_t const caller   { kind == spread_kind::outermost }; // not counted yet
    std::uint32_t const as_spread{ kind != spread_kind::nested    };
    // The clock is read after the word, again in every round, so that it is
    // never behind the period that another process put there (a process with
    // another clock, as in another time namespace, only resets the counts).
    auto & word{ sharing.word_ };
    auto   seen{ word.load( std::memory_order_acquire ) };
    for ( ; ; )
    {
        fields     now  { seen };
        auto const period{ static_cast<std::uint16_t>( sharing.period_() ) };
        if ( period != now.period )
        {
            now.previous = ( period == static_cast<std::uint16_t>( now.period + 1 ) ) ? now.current : counts{};
            now.current  = {};
            now.period   = period;
        }
        auto const threads { now.current.threads + now.previous.threads };
        auto const spreads { now.current.spreads + now.previous.spreads + as_spread };
        auto const share   { sharing.cpus_ / std::max( 1U, spreads ) };
        auto const free    { sharing.cpus_ - std::min( sharing.cpus_, threads ) + 1 - caller }; // the caller of a nested spread is among the threads
        auto const workers { std::min<std::uint32_t>( wanted, std::max( { 1U, share, free } ) - 1 ) };
        auto const add     { workers + caller };
        now.current.threads += add      ;
        now.current.spreads += as_spread;
        auto const counted{ add && ( now.current.threads <= most ) && ( now.current.spreads <= most ) };
        // Without a thread to count (a nested spread that runs on its caller
        // alone), or room for it, the spread runs uncounted.
        if ( !counted || word.compare_exchange_weak( seen, now, std::memory_order_acq_rel, std::memory_order_acquire ) )
        {
            if ( counted )
            {
                p_word_  = &word;
                period_  = period;
                threads_ = static_cast<std::uint16_t>( add       );
                spreads_ = static_cast<std::uint16_t>( as_spread );
            }
            return static_cast<thrd_lite::hardware_concurrency_t>( workers );
        }
    }
}

void cpu_sharing::open_spread::close() noexcept
{
    if ( !p_word_ )
        return;
    auto seen{ p_word_->load( std::memory_order_relaxed ) };
    for ( ; ; )
    {
        fields     now{ seen };
        auto const age{ static_cast<std::uint16_t>( now.period - period_ ) };
        if ( age > 1 )
            break; // forgotten already
        auto & sums{ age ? now.previous : now.current };
        // Never below 0, whatever a process with another clock did: a field that
        // wraps around would change its neighbours.
        sums.threads -= std::min<std::uint32_t>( sums.threads, threads_ );
        sums.spreads -= std::min<std::uint32_t>( sums.spreads, spreads_ );
        // Relaxed: the period is as it was, and only that needs an order (see
        // open()), which a read-modify-write passes on.
        if ( p_word_->compare_exchange_weak( seen, now, std::memory_order_relaxed ) )
            break;
    }
    p_word_ = nullptr;
}

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
