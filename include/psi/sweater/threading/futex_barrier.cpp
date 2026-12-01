////////////////////////////////////////////////////////////////////////////////
///
/// \file futex_barrier.cpp
/// -----------------------
///
/// (c) Copyright Domagoj Saric 2021 - 2023.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
///  See http://www.boost.org for most recent version.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include "futex_barrier.hpp"

#if PSI_THRD_LITE_HAS_FUTEX || PSI_THRD_LITE_HAS_SHARED_FUTEX // Apple's embedded OSes may have only the shared futex (see futex.hpp)

#include "cpp/spin_lock.hpp" //...mrmlj...check adders

#include <boost/assert.hpp>
#include <mutex>
#include <thread> // for yield
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

template <sharing Sharing> basic_futex_barrier<Sharing>::basic_futex_barrier() noexcept : basic_futex_barrier( 0 ) {}
template <sharing Sharing> basic_futex_barrier<Sharing>::basic_futex_barrier( arrival_count_t const initial_value ) noexcept : counter_{ initial_value } {}
#ifndef NDEBUG
template <sharing Sharing> basic_futex_barrier<Sharing>::~basic_futex_barrier() noexcept { BOOST_ASSERT( counter_ == 0 ); }
#endif
template <sharing Sharing>
void basic_futex_barrier<Sharing>::initialize( arrival_count_t const initial_value ) noexcept
{
    BOOST_ASSERT_MSG( counter_ == 0, "Already initialized" );
    counter_.store( initial_value, std::memory_order_release );
}

template <sharing Sharing>
void basic_futex_barrier<Sharing>::add_expected_arrival() noexcept { detail::overflow_checked_add( counter_, typename basic_futex<Sharing>::value_type{ 1 } ); }

template <sharing Sharing> typename basic_futex_barrier<Sharing>::arrival_count_t basic_futex_barrier<Sharing>::actives         () const noexcept { return static_cast<arrival_count_t>( counter_.load( std::memory_order_acquire ) ); }
template <sharing Sharing> bool                                                   basic_futex_barrier<Sharing>::everyone_arrived() const noexcept { return actives() == 0; }

#if PSI_SWEATER_USE_CALLER_THREAD
template <sharing Sharing>
void basic_futex_barrier<Sharing>::use_spin_wait( bool const value ) noexcept requires( Sharing == sharing::process_private ) { spin_wait_ = value; }
#endif // PSI_SWEATER_USE_CALLER_THREAD

template <sharing Sharing>
void basic_futex_barrier<Sharing>::arrive() noexcept
{
    BOOST_ASSERT( counter_ > 0 );
#if PSI_SWEATER_USE_CALLER_THREAD
    if constexpr ( Sharing == sharing::process_private )
    {
        if ( PSI_LIKELY( spin_wait_ ) )
        {
            detail::underflow_checked_dec( counter_ );
            return;
        }
    }
#endif // PSI_SWEATER_USE_CALLER_THREAD
    
    auto const everyone_arrived{ counter_.fetch_sub( 1, std::memory_order_release ) == 1 };
    // Possible race here if this gets accessed after it gets destroyed
    // (goes out of scope in the waiting thread after counter_ reaches zero) -
    // with futexes this is however harmless as the memory pointed to by this
    // is still valid (as in correctly mapped in the process - as a thread's
    // stack space or even, case not used by Sweater, freed heap memory).
    if ( PSI_UNLIKELY( everyone_arrived ) )
    {
#   if 0
        // In case the above scenario happens this check can fail (counter_ can
        // contain garbage).
        BOOST_ASSERT( counter_ == 0 );
#   endif
        counter_.wake_one();
    }
}

template <sharing Sharing>
void basic_futex_barrier<Sharing>::wait() noexcept
{
    // http://locklessinc.com/articles/barriers
    // https://sourceware.org/git/?p=glibc.git;a=blob;f=nptl/pthread_barrier_wait.c
    // https://github.com/forhappy/barriers/blob/master/futex-barrier.c

#if PSI_SWEATER_USE_CALLER_THREAD
    if constexpr ( Sharing == sharing::process_private )
        BOOST_ASSUME( !spin_wait_ );
#endif // PSI_SWEATER_USE_CALLER_THREAD

    for ( ; ; )
    {
        auto const non_arrived_count{ counter_.load( std::memory_order_acquire ) };
        if ( non_arrived_count == 0 )
            return;
        counter_.wait_if_equal( non_arrived_count );
    }
}

#if PSI_SWEATER_USE_CALLER_THREAD
template <sharing Sharing>
#ifdef __clang__
__attribute__(( no_sanitize( "unsigned-integer-overflow" ) ))
#endif
bool basic_futex_barrier<Sharing>::spin_wait( std::uint32_t const nop_spin_count ) noexcept requires( Sharing == sharing::process_private )
{
    BOOST_ASSUME( spin_wait_ );

    auto spin_tries{ nop_spin_count };
    while ( spin_tries-- )
    {
        if ( PSI_LIKELY( everyone_arrived() ) )
            return ( nop_spin_count - spin_tries ) < ( nop_spin_count / 8 );
        nops( 8 );
    }

    while ( PSI_UNLIKELY( !everyone_arrived() ) )
    {
        std::this_thread::yield();
    }
    return true;
}
#endif // PSI_SWEATER_USE_CALLER_THREAD

#if PSI_THRD_LITE_HAS_FUTEX
template class basic_futex_barrier<sharing::process_private>;
#endif
#if PSI_THRD_LITE_HAS_SHARED_FUTEX
template class basic_futex_barrier<sharing::process_shared >;
#endif

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
#endif // PSI_THRD_LITE_HAS_FUTEX || PSI_THRD_LITE_HAS_SHARED_FUTEX
