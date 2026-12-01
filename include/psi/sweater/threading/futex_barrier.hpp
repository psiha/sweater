////////////////////////////////////////////////////////////////////////////////
///
/// \file futex_barrier.hpp
/// -----------------------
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
#pragma once
//------------------------------------------------------------------------------
#include "../impls/generic_config.hpp" //...mrmlj...spaghetti...

#include "futex.hpp"
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

#if defined( _MSC_VER )
#   define PSI_THRD_LITE_NO_UNIQUE_ADDRESS [[ msvc::no_unique_address ]]
#else
#   define PSI_THRD_LITE_NO_UNIQUE_ADDRESS [[ no_unique_address ]]
#endif

namespace detail { struct no_spin_wait {}; }

// Sharing: process_shared places the barrier in memory shared between
// processes (futex.hpp has the contract). A participant that dies before it
// arrives leaves the waiter waiting for good.
template <sharing Sharing>
class basic_futex_barrier
{
public:
    // The participants of a shared barrier may come from many processes, so
    // its count has the full width of the shared futex word instead of the
    // width of a worker index.
    using arrival_count_t = std::conditional_t< Sharing == sharing::process_private, hardware_concurrency_t, std::uint32_t >;

    basic_futex_barrier() noexcept;
    basic_futex_barrier( arrival_count_t initial_value ) noexcept;
#ifndef NDEBUG
   ~basic_futex_barrier() noexcept;
#endif // NDEBUG

    void initialize( arrival_count_t initial_value ) noexcept;

    void add_expected_arrival() noexcept;

    arrival_count_t actives         () const noexcept;
    bool            everyone_arrived() const noexcept;

#if PSI_SWEATER_USE_CALLER_THREAD
    void use_spin_wait( bool value ) noexcept requires( Sharing == sharing::process_private );
#endif // PSI_SWEATER_USE_CALLER_THREAD

    void arrive() noexcept;
    void wait  () noexcept;

#if PSI_SWEATER_USE_CALLER_THREAD
    bool spin_wait( std::uint32_t nop_spin_count = 0 ) noexcept requires( Sharing == sharing::process_private );
#endif // PSI_SWEATER_USE_CALLER_THREAD

private:
    basic_futex<Sharing> counter_;
#if PSI_SWEATER_USE_CALLER_THREAD //...mrmlj...spaghetti...
    // The spin wait mode belongs to the thread pool, which uses only private
    // barriers. A shared barrier leaves the flag out, so that its layout does
    // not depend on how each process that maps it set
    // PSI_SWEATER_USE_CALLER_THREAD.
    PSI_THRD_LITE_NO_UNIQUE_ADDRESS std::conditional_t<Sharing == sharing::process_private, bool, detail::no_spin_wait> spin_wait_{};
#endif // PSI_SWEATER_USE_CALLER_THREAD
}; // class basic_futex_barrier

using futex_barrier = basic_futex_barrier<sharing::process_private>;

#if PSI_THRD_LITE_HAS_SHARED_FUTEX
static_assert( sizeof( basic_futex_barrier<sharing::process_shared> ) == sizeof( basic_futex<sharing::process_shared> ), "the shared barrier is its futex alone" );
#endif

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
