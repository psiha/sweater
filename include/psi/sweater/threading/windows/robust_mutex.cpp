////////////////////////////////////////////////////////////////////////////////
///
/// \file robust_mutex.cpp
/// ----------------------
///
/// (c) Copyright Domagoj Saric 2026.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
///  See http://www.boost.org for most recent version.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include "../robust_mutex.hpp"
#include "kernel_object_name.hpp"

#include <boost/assert.hpp>

#include <algorithm>

#include <windows.h>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

// The kernel mutex Local\psi.thrd_lite.m.<name_> does the locking. Each lock
// opens (or creates) it and keeps the handle in owner_handle_, where only the
// owner reads it, and unlock releases and closes it. state_ is written only
// by the owner:
//   held_bit             set from lock to unlock. Found set by the next owner,
//                        it means the previous owner died while it held the
//                        lock. This also covers the case where the kernel
//                        destroyed the mutex together with its dead owner
//                        (because no other process had it open), and the next
//                        lock created a fresh, unowned one. WAIT_ABANDONED
//                        alone would miss that case, and with the held bit
//                        clear it only means that the owner died inside
//                        unlock, after its data was already consistent.
//   inconsistent_bit     the current owner got owner_died and has not called
//                        make_consistent yet.
//   not_recoverable_bit  an owner unlocked with inconsistent_bit set. Every
//                        lock then fails until the object is constructed
//                        again.
// The kernel mutex is recursive and this lock is not, so owner_thread_ tells
// whether a thread that found held_bit set took the mutex a second time. The
// id of a dead owner can be in use again, but then the mutex was abandoned or
// created afresh, and the wait or the creation reports that.

namespace
{
    constexpr std::uint32_t held_bit           { 1 << 0 };
    constexpr std::uint32_t inconsistent_bit   { 1 << 1 };
    constexpr std::uint32_t not_recoverable_bit{ 1 << 2 };

    DWORD milliseconds( std::chrono::nanoseconds const timeout ) noexcept
    {
        if ( timeout <= std::chrono::nanoseconds::zero() )
            return 0;
        auto const ms{ std::chrono::ceil<std::chrono::milliseconds>( timeout ).count() };
        return static_cast<DWORD>( std::min<std::chrono::milliseconds::rep>( ms, INFINITE - 1 ) );
    }
} // anonymous namespace

robust_mutex:: robust_mutex() noexcept : name_{ detail::new_kernel_object_id() }, owner_handle_{ 0 }, state_{ 0 }, owner_thread_{ 0 } {}
robust_mutex::~robust_mutex() noexcept { BOOST_ASSERT_MSG( !( state_.load( std::memory_order_relaxed ) & held_bit ), "destroying a locked robust_mutex" ); }

lock_status robust_mutex::acquire( unsigned long const milliseconds ) noexcept
{
    auto const mutex{ ::CreateMutexW( nullptr, FALSE, detail::kernel_object_name( L'm', name_ ) ) };
    bool const existed{ ::GetLastError() == ERROR_ALREADY_EXISTS };
    BOOST_ASSERT_MSG( mutex, "cannot create or open the robust_mutex's kernel mutex" );
    if ( !mutex ) [[ unlikely ]]
        return lock_status::busy;
    // Windows ends a timed wait on a timer tick, up to a tick before the
    // timeout elapsed, so a timed out wait waits again until the deadline.
    auto const deadline{ std::chrono::steady_clock::now() + std::chrono::milliseconds{ milliseconds } };
    auto       result  { ::WaitForSingleObject( mutex, milliseconds ) };
    while ( ( result == WAIT_TIMEOUT ) && ( milliseconds != 0 ) && ( milliseconds != INFINITE ) )
    {
        auto const remaining{ deadline - std::chrono::steady_clock::now() };
        if ( remaining <= std::chrono::nanoseconds::zero() )
            break;
        result = ::WaitForSingleObject( mutex, thrd_lite::milliseconds( remaining ) );
    }
    if ( result == WAIT_TIMEOUT )
    {
        ::CloseHandle( mutex );
        return lock_status::busy;
    }
    BOOST_ASSERT( result == WAIT_OBJECT_0 || result == WAIT_ABANDONED );

    auto const state { state_.load( std::memory_order_acquire ) };
    auto const thread{ ::GetCurrentThreadId() };
    if ( existed && ( result == WAIT_OBJECT_0 ) && ( state & held_bit ) && ( owner_thread_.load( std::memory_order_relaxed ) == thread ) )
    {
        BOOST_ASSERT_MSG( milliseconds != INFINITE, "lock of a robust_mutex that the calling thread already holds" );
        BOOST_VERIFY( ::ReleaseMutex( mutex ) );
        ::CloseHandle( mutex );
        return lock_status::busy;
    }

    owner_handle_ = reinterpret_cast<std::uintptr_t>( mutex );
    owner_thread_.store( thread, std::memory_order_relaxed );
    if ( state & not_recoverable_bit )
    {
        release();
        return lock_status::not_recoverable;
    }
    if ( state & held_bit )
    {
        state_.store( held_bit | inconsistent_bit, std::memory_order_relaxed );
        return lock_status::owner_died;
    }
    state_.store( held_bit, std::memory_order_relaxed );
    return lock_status::acquired;
}

void robust_mutex::release() noexcept
{
    auto const mutex{ reinterpret_cast<HANDLE>( static_cast<std::uintptr_t>( owner_handle_ ) ) };
    BOOST_VERIFY( ::ReleaseMutex( mutex ) );
    ::CloseHandle( mutex );
}

lock_status robust_mutex::lock        (                                        ) noexcept { return acquire( INFINITE                ); }
lock_status robust_mutex::try_lock    (                                        ) noexcept { return acquire( 0                       ); }
lock_status robust_mutex::try_lock_for( std::chrono::nanoseconds const timeout ) noexcept { return acquire( milliseconds( timeout ) ); }

void robust_mutex::unlock() noexcept
{
    auto const state{ state_.load( std::memory_order_relaxed ) };
    BOOST_ASSERT_MSG( state & held_bit, "unlock of a robust_mutex that is not locked" );
    state_.store( ( state & inconsistent_bit ) ? not_recoverable_bit : 0, std::memory_order_release );
    release();
}

void robust_mutex::make_consistent() noexcept
{
    BOOST_ASSERT_MSG( state_.load( std::memory_order_relaxed ) & inconsistent_bit, "make_consistent without owner_died" );
    state_.store( held_bit, std::memory_order_relaxed );
}

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
