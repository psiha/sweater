////////////////////////////////////////////////////////////////////////////////
///
/// \file futex.cpp
/// ---------------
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
#include "../futex.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>

#if PSI_THRD_LITE_HAS_FUTEX // macOS: both policies through __ulock (see below)
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

// __ulock_wait / __ulock_wake -- PRIVATE Darwin syscalls (libsystem_kernel),
// declared in no public header. This is the same pair libc++ itself falls
// back to for std::atomic<T>::wait/notify on Apple OS versions predating the
// PUBLIC os_sync_wait_on_address API (macOS 14.4 / iOS 17.4, <os/os_sync_wait_
// on_address.h>) -- see llvm-project's libcxx/include/__atomic/atomic_sync.h.
// Deliberately targeting the older private pair here rather than the new
// public one so this backend also covers pre-14.4 deployment targets. The
// private-API risk (undocumented, unversioned, could disappear without
// notice) is accepted knowingly -- for macOS ONLY, where there is no store
// review gate; on Apple's embedded OSes private syscalls are grounds for App
// Store rejection, so there only the shared futex exists, on the public API
// (the second half of this TU). The prototypes and UL_*/ULF_* constants below
// are reverse-engineered from XNU's bsd/sys/ulock.h (kernel-side source;
// userspace ships no equivalent header) and match what libc++'s fallback path
// and WebKit's ParkingLot declare.
extern "C"
{
    int __ulock_wait( std::uint32_t operation, void * addr, std::uint64_t value, std::uint32_t timeout_us ) noexcept;
    int __ulock_wake( std::uint32_t operation, void * addr, std::uint64_t wake_value ) noexcept;
}

namespace
{
    // 32-bit compare-and-wait. UL_COMPARE_AND_WAIT finds the waiters of a word
    // by its address in the calling process. UL_COMPARE_AND_WAIT_SHARED finds
    // them by the memory object and the offset behind the address, so it
    // works across processes that map the same memory at different addresses.
    // The 64-bit variants (UL_COMPARE_AND_WAIT64[_SHARED]) are not needed:
    // the futex word is 32 bits on every non-Windows backend (see futex.hpp).
    constexpr std::uint32_t UL_COMPARE_AND_WAIT        = 1;
    constexpr std::uint32_t UL_COMPARE_AND_WAIT_SHARED = 3;
    constexpr std::uint32_t ULF_WAKE_ALL               = 0x00000100;
    // Skips the (thread-local) errno round-trip; __ulock_wait/__ulock_wake
    // instead return -error_code directly on failure. Only ETIMEDOUT matters
    // (to wait_if_equal_for): ENOENT "nothing was waiting" and EINTR are all
    // equally "return to the caller's re-check loop" here -- see
    // futex_rw_mutex.hpp's acquire_ro/acquire_rw, which always re-load and
    // re-verify after wait_if_equal returns for any reason.
    constexpr std::uint32_t ULF_NO_ERRNO               = 0x01000000;

    template <sharing Sharing>
    constexpr std::uint32_t compare_and_wait{ Sharing == sharing::process_private ? UL_COMPARE_AND_WAIT : UL_COMPARE_AND_WAIT_SHARED };

    static_assert( sizeof( futex ) == 4 );
    static_assert( sizeof( basic_futex<sharing::process_shared> ) == 4 );
} // anonymous namespace

template <sharing Sharing>
void basic_futex<Sharing>::wake_one() const noexcept
{
    // No ULF_WAKE_ALL: __ulock_wake's default already wakes (at most) a single
    // waiter.
    __ulock_wake( compare_and_wait<Sharing> | ULF_NO_ERRNO, const_cast< basic_futex * >( this ), 0 );
}
template <sharing Sharing> void basic_futex<Sharing>::wake( hardware_concurrency_t ) const noexcept { wake_all(); } // no exact-count API, mirrors windows/futex.cpp
// wake_bitset ignored: __ulock_wake has no per-waiter-category filtering concept --
// see futex.hpp's design-doc comment on the bitset parameter.
template <sharing Sharing>
void basic_futex<Sharing>::wake_all( value_type ) const noexcept
{
    __ulock_wake( compare_and_wait<Sharing> | ULF_WAKE_ALL | ULF_NO_ERRNO, const_cast< basic_futex * >( this ), 0 );
}

// listen_bits ignored: __ulock_wait has no bitset concept -- see futex.hpp.
template <sharing Sharing>
void basic_futex<Sharing>::wait_if_equal( value_type const desired_value, value_type ) const noexcept
{
    // timeout_us == 0 means "wait indefinitely" for __ulock_wait. Return value
    // deliberately ignored (see ULF_NO_ERRNO comment above) -- every caller
    // treats "this returned" (for whatever reason: woken, value already
    // didn't match, spurious, signal-interrupted) as "go re-check", exactly
    // like the Linux FUTEX_WAIT backend (linux/futex.cpp) already does.
    __ulock_wait( compare_and_wait<Sharing> | ULF_NO_ERRNO, const_cast< basic_futex * >( this ), std::uint64_t{ desired_value }, 0 );
}

template <sharing Sharing>
bool basic_futex<Sharing>::wait_if_equal_for( value_type const desired_value, std::chrono::nanoseconds const timeout, value_type ) const noexcept
{
    // __ulock_wait reads a zero timeout as "forever", so a timeout that does
    // not allow sleeping only compares.
    if ( timeout <= std::chrono::nanoseconds::zero() )
        return this->load( std::memory_order_relaxed ) != desired_value;
    // The timeout is a 32 bit count of microseconds (about 71 minutes). A
    // longer one sleeps for that long and then returns as a spurious wake.
    auto const microseconds{ std::chrono::ceil<std::chrono::microseconds>( timeout ).count() };
    auto const clamped     { static_cast<std::uint32_t>( std::min<std::chrono::microseconds::rep>( microseconds, UINT32_MAX ) ) };
    auto const result{ __ulock_wait( compare_and_wait<Sharing> | ULF_NO_ERRNO, const_cast< basic_futex * >( this ), std::uint64_t{ desired_value }, clamped ) };
    return !( result == -ETIMEDOUT && std::chrono::microseconds::rep{ clamped } == microseconds );
}

template struct basic_futex<sharing::process_private>;
template struct basic_futex<sharing::process_shared >;

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------

#elif PSI_THRD_LITE_HAS_SHARED_FUTEX // Apple's embedded OSes: the shared futex on the public API

#include <os/clock.h>
#include <os/os_sync_wait_on_address.h>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

// os_sync_wait_on_address and os_sync_wake_by_address_* with the SHARED flags
// identify the word by the memory object behind its address, like
// UL_COMPARE_AND_WAIT_SHARED (futex.hpp's PSI_THRD_LITE_HAS_SHARED_FUTEX lists
// the deployment targets that guarantee the API). The private futex stays
// unavailable here (see futex.hpp's PSI_THRD_LITE_HAS_FUTEX).

namespace
{
    static_assert( sizeof( basic_futex<sharing::process_shared> ) == 4 );

    void * address( void const * const p_futex ) noexcept { return const_cast< void * >( p_futex ); }
} // anonymous namespace

template <sharing Sharing> void basic_futex<Sharing>::wake_one(                        ) const noexcept { ::os_sync_wake_by_address_any( address( this ), sizeof( *this ), OS_SYNC_WAKE_BY_ADDRESS_SHARED ); }
template <sharing Sharing> void basic_futex<Sharing>::wake    ( hardware_concurrency_t ) const noexcept { wake_all(); } // no exact-count API
template <sharing Sharing> void basic_futex<Sharing>::wake_all( value_type             ) const noexcept { ::os_sync_wake_by_address_all( address( this ), sizeof( *this ), OS_SYNC_WAKE_BY_ADDRESS_SHARED ); }

template <sharing Sharing>
void basic_futex<Sharing>::wait_if_equal( value_type const desired_value, value_type ) const noexcept
{
    ::os_sync_wait_on_address( address( this ), desired_value, sizeof( *this ), OS_SYNC_WAIT_ON_ADDRESS_SHARED );
}

template <sharing Sharing>
bool basic_futex<Sharing>::wait_if_equal_for( value_type const desired_value, std::chrono::nanoseconds const timeout, value_type ) const noexcept
{
    if ( timeout <= std::chrono::nanoseconds::zero() ) // the API rejects a zero timeout
        return this->load( std::memory_order_relaxed ) != desired_value;
    auto const result{ ::os_sync_wait_on_address_with_timeout( address( this ), desired_value, sizeof( *this ), OS_SYNC_WAIT_ON_ADDRESS_SHARED, OS_CLOCK_MACH_ABSOLUTE_TIME, static_cast<std::uint64_t>( timeout.count() ) ) };
    return !( result < 0 && errno == ETIMEDOUT );
}

template struct basic_futex<sharing::process_shared>;

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
#endif // macOS / embedded with the shared futex
