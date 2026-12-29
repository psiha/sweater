////////////////////////////////////////////////////////////////////////////////
///
/// \file steady_deadline.hpp
/// -------------------------
///
/// Copyright (c) Domagoj Saric 2026.
///
/// SPDX-License-Identifier: MIT
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
#include <chrono>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

/// The time on the steady clock when a wait with this limit ends. A limit that
/// reaches past the end of the clock (duration::max(), the usual way to say
/// "wait for ever") gives the clock's last time point, where a plain now() + limit
/// overflows into the past. A negative limit gives now().
template <typename Rep, typename Period>
[[ nodiscard ]] std::chrono::steady_clock::time_point steady_deadline( std::chrono::duration<Rep, Period> const limit ) noexcept
{
    using clock = std::chrono::steady_clock;
    // Compared as floating point seconds, because the limit need not fit the
    // clock's duration. The margin of a second is far more than their rounding.
    using seconds = std::chrono::duration<double>;

    auto const now{ clock::now() };
    if ( !( limit > limit.zero() ) )
        return now;
    if ( seconds{ limit } >= seconds{ clock::time_point::max() - now } - seconds{ 1 } )
        return clock::time_point::max();
    return now + std::chrono::ceil<clock::duration>( limit );
}

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
