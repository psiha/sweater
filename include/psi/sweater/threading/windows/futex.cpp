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
#ifndef __clang__
#pragma once
#endif
//------------------------------------------------------------------------------
#include "../futex.hpp"
#include "kernel_object_name.hpp"

#include <boost/assert.hpp>

#include <algorithm>
#include <climits>

#include <windows.h>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

namespace
{
    // WaitOnAddress and SleepConditionVariableSRW take whole milliseconds:
    // round up, and stay below INFINITE.
    DWORD milliseconds( std::chrono::nanoseconds const timeout ) noexcept
    {
        if ( timeout <= std::chrono::nanoseconds::zero() )
            return 0;
        auto const ms{ std::chrono::ceil<std::chrono::milliseconds>( timeout ).count() };
        return static_cast<DWORD>( std::min<std::chrono::milliseconds::rep>( ms, INFINITE - 1 ) );
    }

    // Windows ends a timed wait on a timer tick, so a wait may time out up to
    // a tick before its timeout elapsed. The timed waits below therefore wait
    // again until a steady clock deadline passed, so that they never report a
    // timeout early.
    template <typename Wait>
    bool wait_until_deadline( std::chrono::nanoseconds const timeout, Wait && wait ) noexcept
    {
        auto const deadline{ std::chrono::steady_clock::now() + timeout };
        for ( auto remaining{ timeout }; ; remaining = deadline - std::chrono::steady_clock::now() )
        {
            if ( wait( milliseconds( remaining ) ) )
                return true;
            if ( std::chrono::steady_clock::now() >= deadline )
                return false;
        }
    }
} // anonymous namespace

// TODO cpp20 version
template <sharing Sharing> void basic_futex<Sharing>::wake_one() const noexcept { ::WakeByAddressSingle( const_cast< basic_futex * >( this ) ); }
// wake_bitset ignored: WakeByAddress* has no per-waiter-category filtering concept --
// see futex.hpp's design-doc comment on the bitset parameter.
template <sharing Sharing> void basic_futex<Sharing>::wake_all( value_type ) const noexcept { ::WakeByAddressAll( const_cast< basic_futex * >( this ) ); }

template <sharing Sharing> void basic_futex<Sharing>::wake( hardware_concurrency_t ) const noexcept { wake_all(); } // no exact-count API

// listen_bits ignored: WaitOnAddress has no bitset concept -- see futex.hpp.
template <sharing Sharing>
void basic_futex<Sharing>::wait_if_equal( value_type const desired_value, value_type ) const noexcept
{
    BOOST_VERIFY( ::WaitOnAddress( const_cast< basic_futex * >( this ), const_cast< value_type * >( &desired_value ), sizeof( *this ), INFINITE ) );
}

template <sharing Sharing>
bool basic_futex<Sharing>::wait_if_equal_for( value_type const desired_value, std::chrono::nanoseconds const timeout, value_type ) const noexcept
{
    return wait_until_deadline( timeout, [ & ]( DWORD const ms ) noexcept
    {
        auto const woken{ ::WaitOnAddress( const_cast< basic_futex * >( this ), const_cast< value_type * >( &desired_value ), sizeof( *this ), ms ) };
        BOOST_ASSERT( woken || ::GetLastError() == ERROR_TIMEOUT );
        return woken != FALSE;
    } );
}

// basic_futex<sharing::process_shared> is a separate class (futex.hpp), so
// this instantiates the private futex only.
template struct basic_futex<sharing::process_private>;


// ---------------------------------------------------------------------------
// The process shared futex
// ---------------------------------------------------------------------------
// Windows offers no wait on an address that crosses processes, so waiters
// sleep on named kernel semaphores, which any process opens by name. Tokens
// released into one semaphore could however be taken by any later sleeper on
// it, including one that started waiting after the wake for another value,
// which would leave a woken sleeper asleep. So the waiters are counted in
// generations, and each generation has its own semaphore:
//
//   waiters_  the current generation (high 32 bits) and the number of waiters
//             registered in it (low 32 bits), changed only by CAS.
//   name_     with a generation, names that generation's semaphore:
//             Local\psi.thrd_lite.f.<name_>.<generation>.
//
// wait: open (or create) the current generation's semaphore, register in
//   that generation (a CAS that fails if the generation moved on, in which
//   case it starts over with the new one), then recheck the word and sleep on
//   the semaphore if the word still holds the expected value. A waiter that
//   does not sleep, or that times out, deregisters if its generation is still
//   current.
// wake: if any waiter is registered, end the generation (a CAS that keeps the
//   generation's count and resets the new one's to zero) and release that
//   many tokens into the ended generation's semaphore. Only that generation's
//   waiters sleep on it, so each of them finds a token. A registered waiter
//   that did not sleep (or timed out after the wake counted it) leaves its
//   token unused in a semaphore that nobody waits on any more, and the
//   kernel destroys that semaphore with its last handle.
//
// Missed wakeups: the waiter registers (a seq_cst RMW) and issues a seq_cst
// fence before it rechecks the word. The waker issues a seq_cst fence after
// the caller changed the word and before it reads waiters_. Either the
// waker's fence comes first in the single total order of seq_cst operations,
// and then the waiter's recheck sees the new value and does not sleep, or the
// waiter's fence comes first, and then the waker sees the registration (or a
// later state, in which another wake already counted this waiter).
//
// Lifetime of a semaphore: a waiter opens it before it registers and closes
// it only after it woke or deregistered, so the semaphore exists while any
// waiter that a wake counts can still sleep on it. If all counted waiters
// already left, the waker creates a fresh semaphore, releases the tokens
// into it and the kernel destroys it when the waker closes it.
//
// A process that dies while it waits keeps its registration until the next
// wake, which releases one token for it. Nothing else is left behind.
// Every wake wakes the whole generation, so wake_one and wake( n ) are
// wake_all, which the callers tolerate as spurious wakes.
// ---------------------------------------------------------------------------

namespace
{
    using shared_futex = basic_futex<sharing::process_shared>;

    constexpr std::uint64_t one_generation{ std::uint64_t{ 1 } << 32 };

    std::uint32_t generation( std::uint64_t const waiters ) noexcept { return static_cast<std::uint32_t>( waiters >> 32 ); }
    std::uint32_t count     ( std::uint64_t const waiters ) noexcept { return static_cast<std::uint32_t>( waiters       ); }

    HANDLE open_semaphore( std::uint64_t const name, std::uint32_t const generation ) noexcept
    {
        auto const handle{ ::CreateSemaphoreW( nullptr, 0, LONG_MAX, detail::kernel_object_name( L'f', name, generation ) ) };
        BOOST_ASSERT_MSG( handle, "cannot create or open the shared futex's semaphore" );
        return handle;
    }

    static_assert( sizeof ( shared_futex ) == 24 );
    static_assert( alignof( shared_futex ) ==  8 );
} // anonymous namespace

shared_futex::basic_futex( value_type const initial_value ) noexcept
    : std::atomic<std::uint32_t>{ initial_value }, waiters_{ 0 }, name_{ detail::new_kernel_object_id() }
{}

void shared_futex::wake_one(                        ) const noexcept { wake_all(); }
void shared_futex::wake    ( hardware_concurrency_t ) const noexcept { wake_all(); }
void shared_futex::wake_all( value_type             ) const noexcept
{
    std::atomic_thread_fence( std::memory_order_seq_cst ); // the waker's half of the pairing described above
    auto waiters{ waiters_.load( std::memory_order_relaxed ) };
    while ( count( waiters ) != 0 )
    {
        auto const next_generation{ ( waiters & ~std::uint64_t{ UINT32_MAX } ) + one_generation };
        if ( waiters_.compare_exchange_weak( waiters, next_generation, std::memory_order_relaxed, std::memory_order_relaxed ) )
        {
            if ( auto const semaphore{ open_semaphore( name_, generation( waiters ) ) } )
            {
                BOOST_VERIFY( ::ReleaseSemaphore( semaphore, static_cast<LONG>( std::min<std::uint32_t>( count( waiters ), LONG_MAX ) ), nullptr ) );
                ::CloseHandle( semaphore );
            }
            return;
        }
    }
}

bool shared_futex::wait( value_type const desired_value, unsigned long const milliseconds ) const noexcept
{
    // Register in the current generation while holding its semaphore open.
    auto   waiters  { waiters_.load( std::memory_order_relaxed ) };
    HANDLE semaphore;
    for ( ; ; )
    {
        auto const my_generation{ generation( waiters ) };
        semaphore = open_semaphore( name_, my_generation );
        if ( !semaphore ) [[ unlikely ]]
        {
            // No kernel object (out of resources or no access): sleep a
            // little and report a spurious wake, so that callers poll rather
            // than spin or hang.
            ::Sleep( std::min( milliseconds, 1UL ) );
            return true;
        }
        bool registered{ false };
        while ( generation( waiters ) == my_generation )
        {
            if ( waiters_.compare_exchange_weak( waiters, waiters + 1, std::memory_order_seq_cst, std::memory_order_relaxed ) )
            {
                registered = true;
                break;
            }
        }
        if ( registered )
            break;
        ::CloseHandle( semaphore );
    }
    auto const my_generation{ generation( waiters ) };

    std::atomic_thread_fence( std::memory_order_seq_cst ); // the waiter's half of the pairing described above
    bool timed_out{ false };
    if ( this->load( std::memory_order_relaxed ) == desired_value )
    {
        auto const result{ ::WaitForSingleObject( semaphore, milliseconds ) };
        if ( result == WAIT_OBJECT_0 ) // a wake counted (and so deregistered) this waiter
        {
            ::CloseHandle( semaphore );
            return true;
        }
        BOOST_ASSERT( result == WAIT_TIMEOUT );
        timed_out = true;
    }

    // Did not sleep or timed out: deregister unless a wake already counted
    // this waiter (moved on to a new generation).
    waiters = waiters_.load( std::memory_order_relaxed );
    while ( generation( waiters ) == my_generation )
    {
        if ( waiters_.compare_exchange_weak( waiters, waiters - 1, std::memory_order_relaxed, std::memory_order_relaxed ) )
            break;
    }
    ::CloseHandle( semaphore );
    return !timed_out;
}

void shared_futex::wait_if_equal( value_type const desired_value, value_type ) const noexcept
{
    static_cast<void>( wait( desired_value, INFINITE ) );
}

bool shared_futex::wait_if_equal_for( value_type const desired_value, std::chrono::nanoseconds const timeout, value_type ) const noexcept
{
    if ( timeout <= std::chrono::nanoseconds::zero() )
        return this->load( std::memory_order_relaxed ) != desired_value;
    return wait_until_deadline( timeout, [ & ]( DWORD const ms ) noexcept { return wait( desired_value, ms ); } );
}

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
