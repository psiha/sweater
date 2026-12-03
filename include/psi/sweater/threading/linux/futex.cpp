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

#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>

//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

namespace
{
    static_assert( sizeof( futex ) == 4 );
    static_assert( sizeof( basic_futex<sharing::process_shared> ) == 4 );
    static_assert( futex::all_bits == FUTEX_BITSET_MATCH_ANY );

    // FUTEX_PRIVATE_FLAG lets the kernel identify the word by its address in
    // the calling process. Without it the kernel identifies the word by the
    // memory object (and the offset in it) that the address maps, which is
    // what makes a futex in shared memory work across processes, at whatever
    // address each of them mapped it.
    template <sharing Sharing>
    constexpr int sharing_flag{ Sharing == sharing::process_private ? FUTEX_PRIVATE_FLAG : 0 };

    template <sharing Sharing>
    void futex( void const * const addr1, int const op, std::uint32_t const arg ) noexcept
    {
        ::syscall( SYS_futex, addr1, op | sharing_flag<Sharing>, arg, nullptr, nullptr, 0 );
    }

    // val3 (bitset) variants: FUTEX_WAIT_BITSET/FUTEX_WAKE_BITSET behave exactly like
    // FUTEX_WAIT/FUTEX_WAKE when the bitset is FUTEX_BITSET_MATCH_ANY (== futex::all_bits),
    // so these subsume the plain ops above -- kept separate (rather than always going
    // through this path) only so a build with an older/stripped-down <linux/futex.h> that
    // happens to lack the _BITSET op codes can still fall back to the plain ops for
    // callers that never pass a real bitset (see futex_wait/futex_wake below, unchanged).
    template <sharing Sharing>
    void futex_bitset( void const * const addr1, int const op, std::uint32_t const arg, std::uint32_t const bitset ) noexcept
    {
        // FUTEX_WAIT_BITSET's timeout arg (null here = block indefinitely) is
        // an ABSOLUTE time if non-null (unlike FUTEX_WAIT's relative timeout),
        // see wait_if_equal_for below.
        ::syscall( SYS_futex, addr1, op | sharing_flag<Sharing>, arg, nullptr, nullptr, bitset );
    }

    template <sharing Sharing> void futex_wait( void const * const addr, std::uint32_t const val             ) noexcept { return futex<Sharing>( addr, FUTEX_WAIT, val             ); }
    template <sharing Sharing> void futex_wake( void const * const addr, std::uint32_t const waiters_to_wake ) noexcept { return futex<Sharing>( addr, FUTEX_WAKE, waiters_to_wake ); }

    // A 32 bit build with a 64 bit time_t (glibc's _TIME_BITS=64) passes a
    // timespec that only futex_time64 reads correctly.
#if defined( SYS_futex_time64 )
    constexpr long timed_futex_syscall{ sizeof( timespec{}.tv_sec ) > sizeof( long ) ? SYS_futex_time64 : SYS_futex };
#else
    constexpr long timed_futex_syscall{ SYS_futex };
#endif

    constexpr timespec to_timespec( std::chrono::nanoseconds const duration ) noexcept
    {
        auto const seconds{ std::chrono::duration_cast<std::chrono::seconds>( duration ) };
        return { static_cast<decltype( timespec::tv_sec )>( seconds.count() ), static_cast<decltype( timespec::tv_nsec )>( ( duration - seconds ).count() ) };
    }
} // anonymous namespace

template <sharing Sharing> void basic_futex<Sharing>::wake_one(                                              ) const noexcept { wake( 1 ); }
template <sharing Sharing> void basic_futex<Sharing>::wake    ( hardware_concurrency_t const waiters_to_wake ) const noexcept { futex_wake<Sharing>( this, waiters_to_wake ); }
template <sharing Sharing> void basic_futex<Sharing>::wake_all( value_type const wake_bitset ) const noexcept
{
    if ( wake_bitset == all_bits ) { futex_wake<Sharing>( this, INT_MAX ); return; } // plain FUTEX_WAKE fast path
    futex_bitset<Sharing>( this, FUTEX_WAKE_BITSET, INT_MAX, wake_bitset );
}

template <sharing Sharing>
void basic_futex<Sharing>::wait_if_equal( value_type const desired_value, value_type const listen_bits ) const noexcept
{
    if ( listen_bits == all_bits ) { futex_wait<Sharing>( this, desired_value ); return; } // plain FUTEX_WAIT fast path
    futex_bitset<Sharing>( this, FUTEX_WAIT_BITSET, desired_value, listen_bits );
}

template <sharing Sharing>
bool basic_futex<Sharing>::wait_if_equal_for( value_type const desired_value, std::chrono::nanoseconds const timeout, value_type const listen_bits ) const noexcept
{
    auto const relative{ to_timespec( std::max( timeout, std::chrono::nanoseconds::zero() ) ) };
    long result;
    if ( listen_bits == all_bits )
    {
        // FUTEX_WAIT takes a relative timeout and measures it on CLOCK_MONOTONIC.
        result = ::syscall( timed_futex_syscall, this, FUTEX_WAIT | sharing_flag<Sharing>, desired_value, &relative, nullptr, 0 );
    }
    else
    {
        // FUTEX_WAIT_BITSET takes an absolute CLOCK_MONOTONIC deadline.
        timespec deadline;
        ::clock_gettime( CLOCK_MONOTONIC, &deadline );
        deadline.tv_sec  += relative.tv_sec;
        deadline.tv_nsec += relative.tv_nsec;
        if ( deadline.tv_nsec >= 1'000'000'000 ) { ++deadline.tv_sec; deadline.tv_nsec -= 1'000'000'000; }
        result = ::syscall( timed_futex_syscall, this, FUTEX_WAIT_BITSET | sharing_flag<Sharing>, desired_value, &deadline, nullptr, listen_bits );
    }
    return !( result == -1 && errno == ETIMEDOUT );
}

template struct basic_futex<sharing::process_private>;
template struct basic_futex<sharing::process_shared >;

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
