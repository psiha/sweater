////////////////////////////////////////////////////////////////////////////////
///
/// \file fired_work.hpp
/// --------------------
///
/// What the shops share to run single items.
///
/// (c) Copyright Domagoj Saric 2026.
///
/// SPDX-License-Identifier: MIT
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
#include "dispatch_tracking.hpp"

#include <memory>
#include <new>
#include <type_traits>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

/// fire_and_forget() for the shops on the operating system's pools, whose static
/// submit_raw() can queue a call at any time (see coroutine_awaiters.hpp).
template <typename Shop>
class with_fire_and_forget
{
public:
    /// Returns false when there is no memory for the work. An exception from the
    /// construction of the copy that the pool runs reaches the caller. When the
    /// pool cannot take the work, it runs in this call.
    template <typename F>
    static bool fire_and_forget( F && work ) noexcept( std::is_nothrow_constructible_v<std::remove_reference_t<F>, F &&> )
    {
        using Functor = std::remove_reference_t<F>;
        static_assert( noexcept( std::declval<std::decay_t<F> &>()() ), "Fire and forget work has to be noexcept" );

        void * context{ nullptr };
        if constexpr ( fits_a_pointer<Functor> )
        {
            ::new ( &context ) Functor( std::forward<F>( work ) );
        }
        else
        {
            auto * const p_work{ new ( std::nothrow ) Functor( std::forward<F>( work ) ) };
            if ( !p_work ) [[ unlikely ]]
                return false;
            context = const_cast<std::remove_const_t<Functor> *>( p_work );
        }

        detail::in_flight_inc();
        if ( !Shop::template submit_raw<&run<Functor>>( context ) ) [[ unlikely ]]
            run<Functor>( context );
        return true;
    }

private:
    // Such work travels in the context pointer itself, any other on the heap.
    template <typename Functor>
    static constexpr bool fits_a_pointer
    {
        ( sizeof ( Functor ) <= sizeof ( void * ) ) &&
        ( alignof( Functor ) <= alignof( void * ) ) &&
        std::is_trivially_copyable_v    <Functor>   &&
        std::is_trivially_destructible_v<Functor>
    };

    template <typename Functor>
    static void run( void * context ) noexcept
    {
        // Destroyed last: what the work captured is gone once the count says so.
        struct in_flight_guard { ~in_flight_guard() noexcept { detail::in_flight_dec(); } } const guard{};
        if constexpr ( fits_a_pointer<Functor> )
            ( *std::launder( reinterpret_cast<Functor *>( &context ) ) )();
        else
            ( *std::unique_ptr<Functor>{ static_cast<Functor *>( context ) } )();
    }
}; // class with_fire_and_forget

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
