////////////////////////////////////////////////////////////////////////////////
///
/// \file wait_until_deadline.hpp
/// -----------------------------
///
/// (c) Copyright Domagoj Saric 2026.
///
/// SPDX-License-Identifier: MIT
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
#include "../condvar_wait_until.hpp"
#include "../steady_deadline.hpp"
//------------------------------------------------------------------------------
namespace psi::thrd_lite::detail
{
//------------------------------------------------------------------------------

// Calls wait( milliseconds ), which returns false when it timed out, until it
// returns true or the timeout has elapsed. Windows ends a timed wait on a timer
// tick, up to a tick before its timeout, so a wait that timed out is repeated
// until the deadline has passed: a timeout is never reported early.
template <typename Wait>
bool wait_until_deadline( std::chrono::nanoseconds const timeout, Wait && wait ) noexcept
{
    auto const deadline{ steady_deadline( timeout ) };
    for ( auto remaining{ timeout }; ; )
    {
        if ( wait( clamp_timeout_ms( std::chrono::ceil<std::chrono::milliseconds>( remaining ) ) ) )
            return true;
        remaining = deadline - std::chrono::steady_clock::now();
        if ( remaining <= remaining.zero() )
            return false;
    }
}

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite::detail
//------------------------------------------------------------------------------
