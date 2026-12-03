////////////////////////////////////////////////////////////////////////////////
///
/// \file futex.cpp
/// ---------------
///
/// (c) Copyright Domagoj Saric 2021.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
///  See http://www.boost.org for most recent version.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include "../futex.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cmath>

#include <emscripten/threading.h>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

namespace
{
    static_assert( sizeof( futex ) == 4 );
    auto void_cast( void const * p_futex ) noexcept { return const_cast< volatile void * >( p_futex ); }
}

// Processes never share memory under Emscripten, so only the private futex
// exists (futex.hpp's PSI_THRD_LITE_HAS_SHARED_FUTEX).
template <sharing Sharing> void basic_futex<Sharing>::wake_one(                                              ) const noexcept { wake( 1 ); }
template <sharing Sharing> void basic_futex<Sharing>::wake    ( hardware_concurrency_t const waiters_to_wake ) const noexcept { emscripten_futex_wake( void_cast( this ), waiters_to_wake ); }
// wake_bitset ignored: Emscripten's futex emulation has no bitset concept -- see
// futex.hpp's design-doc comment on the bitset parameter.
template <sharing Sharing> void basic_futex<Sharing>::wake_all( value_type ) const noexcept { emscripten_futex_wake( void_cast( this ), INT_MAX ); }

// listen_bits ignored: see above.
template <sharing Sharing>
void basic_futex<Sharing>::wait_if_equal( value_type const desired_value, value_type ) const noexcept
{
    emscripten_futex_wait( void_cast( this ), desired_value, INFINITY );
}

template <sharing Sharing>
bool basic_futex<Sharing>::wait_if_equal_for( value_type const desired_value, std::chrono::nanoseconds const timeout, value_type ) const noexcept
{
    auto const milliseconds{ std::chrono::duration<double, std::milli>( std::max( timeout, std::chrono::nanoseconds::zero() ) ).count() };
    return emscripten_futex_wait( void_cast( this ), desired_value, milliseconds ) != -ETIMEDOUT;
}

template struct basic_futex<sharing::process_private>;

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
