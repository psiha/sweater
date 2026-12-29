////////////////////////////////////////////////////////////////////////////////
///
/// \file spread_chunked.hpp
/// ------------------------
///
/// (c) Copyright Domagoj Saric 2021.
///
/// SPDX-License-Identifier: MIT
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
#include "threading/hardware_concurrency.hpp"

#include <boost/assert.hpp>
#include <algorithm>
#include <cstdint>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

using iterations_t = std::uint32_t;

/// Iterations cut into a number of chunks that are as long as each other, or for
/// the first ones one iteration longer. With at least as many iterations as
/// chunks no chunk is empty.
class chunked_spread
{
public:
    constexpr chunked_spread() noexcept = default;
    constexpr chunked_spread( iterations_t const iterations, iterations_t const number_of_chunks ) noexcept
        :
        size_       { iterations / number_of_chunks },
        longer_ones_{ iterations % number_of_chunks }
    {}

    constexpr iterations_t start_of( iterations_t const chunk ) const noexcept { return chunk * size_ + std::min( chunk, longer_ones_ ); }

    constexpr std::pair<iterations_t, iterations_t> chunk_range( iterations_t const chunk ) const noexcept
    {
        auto const start{ start_of( chunk )                         };
        auto const end  { start + size_ + ( chunk < longer_ones_ ) };
        BOOST_ASSERT_MSG( start < end, "an empty chunk" );
        return { start, end };
    }

private:
    iterations_t size_       { 0 };
    iterations_t longer_ones_{ 0 };
}; // class chunked_spread


/// For spreads that require limiting the number of work invocations to hardware_concurrency_max.
template <typename Shop, typename F>
void spread_chunked( Shop & shop, F && work, iterations_t const iterations ) noexcept
{
    auto const number_of_chunks{ thrd_lite::get_hardware_concurrency_max() }; // to be turned into a parameter if needed later
    auto /*const*/ worker
    {
        [
            &work,
            setup = chunked_spread{ iterations, number_of_chunks }
        ]
        ( iterations_t const first_chunk, iterations_t const end_chunk ) noexcept
        {
            work( setup.start_of( first_chunk ), setup.start_of( end_chunk ) ); // several chunks when the spread runs on its caller alone
        }
    };
    // The chunks after the last iteration are empty: none of them is started.
    shop.spread_the_sweat( std::min<iterations_t>( number_of_chunks, iterations ), worker );
}

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
