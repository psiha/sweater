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

#if PSI_THRD_LITE_HAS_ROBUST_MUTEX && !defined( _WIN32 )

#include <boost/assert.hpp>

#include <algorithm>
#include <cerrno>
#include <ctime>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

namespace
{
    lock_status status( int const result ) noexcept
    {
        switch ( result )
        {
            case 0              : return lock_status::acquired;
            case EOWNERDEAD     : return lock_status::owner_died;
            case ENOTRECOVERABLE: return lock_status::not_recoverable;
            default:
                // EDEADLK: the calling thread already holds it (an error checking mutex reports that, other mutexes say EBUSY).
                BOOST_ASSERT_MSG( result == EBUSY || result == ETIMEDOUT || result == EDEADLK, "unexpected pthread_mutex error" );
                return lock_status::busy;
        }
    }

    // At most the last time that nanoseconds count (see steady_deadline.hpp, which knows one clock only).
    timespec deadline( clockid_t const clock, std::chrono::nanoseconds const timeout ) noexcept
    {
        using std::chrono::nanoseconds;
        timespec time;
        ::clock_gettime( clock, &time );
        auto const now    { std::chrono::seconds{ time.tv_sec } + nanoseconds{ time.tv_nsec } };
        auto const total  { now + std::clamp( timeout, nanoseconds::zero(), nanoseconds::max() - now ) };
        auto const seconds{ std::chrono::duration_cast<std::chrono::seconds>( total ) };
        return { static_cast<decltype( timespec::tv_sec )>( seconds.count() ), static_cast<decltype( timespec::tv_nsec )>( ( total - seconds ).count() ) };
    }
} // anonymous namespace

robust_mutex::robust_mutex() noexcept
{
    pthread_mutexattr_t attributes;
    BOOST_VERIFY( ::pthread_mutexattr_init     ( &attributes                          ) == 0 );
    BOOST_VERIFY( ::pthread_mutexattr_setpshared( &attributes, PTHREAD_PROCESS_SHARED ) == 0 );
    BOOST_VERIFY( ::pthread_mutexattr_setrobust ( &attributes, PTHREAD_MUTEX_ROBUST   ) == 0 );
#ifndef NDEBUG
    BOOST_VERIFY( ::pthread_mutexattr_settype   ( &attributes, PTHREAD_MUTEX_ERRORCHECK ) == 0 );
#endif
    BOOST_VERIFY( ::pthread_mutex_init( &mutex_, &attributes ) == 0 );
    BOOST_VERIFY( ::pthread_mutexattr_destroy( &attributes ) == 0 );
}

robust_mutex::~robust_mutex() noexcept { BOOST_VERIFY( ::pthread_mutex_destroy( &mutex_ ) == 0 ); }

lock_status robust_mutex::lock() noexcept
{
    auto const result{ ::pthread_mutex_lock( &mutex_ ) };
    BOOST_ASSERT_MSG( result != EDEADLK, "lock of a robust_mutex that the calling thread already holds" );
    return status( result );
}
lock_status robust_mutex::try_lock() noexcept { return status( ::pthread_mutex_trylock( &mutex_ ) ); }

lock_status robust_mutex::try_lock_for( std::chrono::nanoseconds const timeout ) noexcept
{
#if defined( __GLIBC__ ) && ( ( __GLIBC__ > 2 ) || ( ( __GLIBC__ == 2 ) && ( __GLIBC_MINOR__ >= 30 ) ) )
    auto const until{ deadline( CLOCK_MONOTONIC, timeout ) };
    return status( ::pthread_mutex_clocklock( &mutex_, CLOCK_MONOTONIC, &until ) );
#else
    auto const until{ deadline( CLOCK_REALTIME, timeout ) };
    return status( ::pthread_mutex_timedlock( &mutex_, &until ) );
#endif
}

void robust_mutex::unlock         () noexcept { BOOST_VERIFY( ::pthread_mutex_unlock    ( &mutex_ ) == 0 ); }
void robust_mutex::make_consistent() noexcept { BOOST_VERIFY( ::pthread_mutex_consistent( &mutex_ ) == 0 ); }

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
#endif // PSI_THRD_LITE_HAS_ROBUST_MUTEX && !_WIN32
