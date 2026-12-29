////////////////////////////////////////////////////////////////////////////////
///
/// \file spin_lock.cpp
/// -------------------
///
/// (c) Copyright Domagoj Saric 2016 - 2021.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
///  See http://www.boost.org for most recent version.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include "spin_lock.hpp"
#include <psi/build/attributes.hpp>
#include <psi/build/disable_warnings.hpp>

#include "../hardware_concurrency.hpp"

#include <boost/assert.hpp>
#include <limits>

#if defined( _MSC_VER ) && !defined( __clang__ )
#include <intrin.h>
#endif
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

namespace detail
{
    template < typename T >
    void overflow_checked_add( std::atomic<T> & object, T const value ) noexcept
    {
        BOOST_VERIFY( object.fetch_add( value, std::memory_order_acquire ) < std::numeric_limits<T>::max() );
    }
    template < typename T >
    void overflow_checked_inc( std::atomic<T> & object ) noexcept
    {
        overflow_checked_add( object, static_cast< T >( 1 ) );
    }
    template < typename T >
    void underflow_checked_dec( std::atomic<T> & object ) noexcept
    {
        BOOST_VERIFY( object.fetch_sub( 1, std::memory_order_release ) > 0 );
    }

    template void overflow_checked_add ( std::atomic<hardware_concurrency_t> &, hardware_concurrency_t ) noexcept;
    template void overflow_checked_inc ( std::atomic<hardware_concurrency_t> &                         ) noexcept;
    template void underflow_checked_dec( std::atomic<hardware_concurrency_t> &                         ) noexcept;

    template void overflow_checked_add ( std::atomic<std::uint32_t> &, std::uint32_t ) noexcept;
    template void overflow_checked_inc ( std::atomic<std::uint32_t> &                ) noexcept;
    template void underflow_checked_dec( std::atomic<std::uint32_t> &                ) noexcept;
} // detail

PSI_COLD
void nop() noexcept // 'minimally-hot' spin nop
{
    // TODO http://open-std.org/JTC1/SC22/WG21/docs/papers/2016/p0514r0.pdf
    // ARM64EC also defines the x86-64 macros, so the ARM branches come first.
    // Arm gets yield: isb makes a spin step 20 to 27 times longer, and at the
    // same spin duration it brings no clear gain (see docs/platforms.md).
#if   defined( __aarch64__ ) || ( defined( _M_ARM64EC ) && defined( __clang__ ) )
    asm volatile( "yield" ::: "memory" );
#elif defined( __i386__ ) || ( defined( __x86_64__ ) && !defined( _M_ARM64EC ) )
    asm volatile( "rep; nop" ::: "memory" );
#elif defined( __GNUC__ )
    asm volatile( "" ::: "memory" );
#elif defined( _MSC_VER )
#   if defined( _M_ARM64 ) || defined( _M_ARM64EC )
        __yield();
#   else
        _mm_pause();
#   endif
#endif
}

void nops( std::uint8_t const count ) noexcept { for ( auto i{ 0 }; i < count; ++i ) nop(); }

// http://locklessinc.com/articles/locks
// Every enqueue of the fire path takes and releases a producer token's lock:
// inlined into the callers (with LTO also into those in other translation
// units), see PSI_SWEATER_LTO_INLINE.
PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_GCC_OR_CLANG_DISABLE( -Wattributes ) // GCC: always_inline without inline, see PSI_SWEATER_LTO_INLINE
PSI_SWEATER_LTO_INLINE void spin_lock::lock    () noexcept
{
    while ( !try_lock() ) [[ unlikely ]]
    {
        // Only read while it is held: a write takes the cache line from the
        // thread that has to release the lock.
        do { nop(); } while ( flag_.test( std::memory_order_relaxed ) );
    }
}
PSI_SWEATER_LTO_INLINE bool spin_lock::try_lock() noexcept { return !flag_.test_and_set( std::memory_order_acquire ); }
PSI_SWEATER_LTO_INLINE void spin_lock::unlock  () noexcept { flag_.clear( std::memory_order_release ); }
PSI_WARNING_DISABLE_POP()

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
