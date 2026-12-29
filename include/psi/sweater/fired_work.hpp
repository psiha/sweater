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
#include "threading/future.hpp"
#if PSI_SWEATER_HAS_OUTCOME
#include "threading/outcome_future.hpp"
#endif

#include <boost/core/no_exceptions_support.hpp>

#include <exception>
#include <future>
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

/// The calls that are built on a shop's fire_and_forget(). Every shop derives
/// from this. Where it can be called from is what the shop says about its
/// fire_and_forget(). When that refuses the work, the result is a std::bad_alloc.
template <typename Shop>
class with_dispatch
{
private:
    template <typename Work, typename After>
    struct work_then_after
    {
        Work  work ;
        After after;

        void operator()() noexcept
        {
            static_assert( noexcept( work () ), "Work must be noexcept"  );
            static_assert( noexcept( after() ), "After must be noexcept" );
            work ();
            after();
        }
    }; // struct work_then_after

    template <typename F>
    using result_of = std::invoke_result_t<std::decay_t<F> &>;

public:
    /// Runs `work` and then `after`, one after the other, like one fired work.
    template <typename Work, typename After>
    bool fire_with_after( Work && work, After && after ) noexcept
    (
        std::is_nothrow_constructible_v<std::decay_t<Work >, Work  &&> &&
        std::is_nothrow_constructible_v<std::decay_t<After>, After &&> &&
        noexcept( std::declval<Shop &>().fire_and_forget( std::declval<work_then_after<std::decay_t<Work>, std::decay_t<After>>>() ) )
    )
    {
        return self().fire_and_forget( work_then_after<std::decay_t<Work>, std::decay_t<After>>{ std::forward<Work>( work ), std::forward<After>( after ) } );
    }

    /// Runs the work like fire_and_forget() and returns a std::future of what it
    /// returns or throws.
    template <typename F>
    auto dispatch( F && work )
    {
        return dispatch_with_promise<result_of<F>>( std::forward<F>( work ), []
        {
            std::promise<result_of<F>> promise;
            auto future{ promise.get_future() };
            return std::pair{ std::move( promise ), std::move( future ) };
        } );
    }

    /// Leaner alternative to dispatch(): same single-result contract, but the
    /// completion is a thrd_lite::future (futex-signaled slot) instead of a
    /// std::future (its own heap-allocated shared state + mutex/condvar) --
    /// see threading/future.hpp for the rationale.
    template <typename F>
    auto dispatch_lite( F && work )
    {
        return dispatch_with_promise<result_of<F>>( std::forward<F>( work ), thrd_lite::make_promise_future<result_of<F>> );
    }

    /// dispatch_lite() into a result slot that the caller keeps in its own
    /// frame or object (thrd_lite::result_slot, threading/future.hpp): nothing
    /// is allocated for the result. The generic pool allocates nothing for the
    /// work and the pointer to the slot either when they fit the small buffer of
    /// a work item. The caller takes the result from the slot, and
    /// must keep the slot until the result has arrived (its destructor waits).
    /// A failure to queue the work arrives in the slot as an exception. The
    /// worker destroys the work after the result has arrived, so what the work
    /// captures by value must not refer to the caller's frame.
    /// \pre The slot's previous result, if any, has arrived.
    template <typename T, typename F>
    void dispatch_lite( thrd_lite::result_slot<T> & slot, F && work ) noexcept
    {
        static_assert( std::is_same_v<T, result_of<F>>, "The slot holds what the work returns" );
        slot.expect_result();
        BOOST_TRY
        {
            if ( !self().fire_and_forget( [ p_slot = &slot, f = std::forward<F>( work ) ]() mutable noexcept { p_slot->run( f ); } ) ) [[ unlikely ]]
                slot.set_exception( std::make_exception_ptr( std::bad_alloc() ) );
        }
        BOOST_CATCH( ... ) // the work did not move or the item did not get its memory: the work was not queued
        {
            slot.set_exception( std::current_exception() );
        }
        BOOST_CATCH_END
    }

#if PSI_SWEATER_HAS_OUTCOME
    /// Third alternative to dispatch()/dispatch_lite(): completion is a
    /// thrd_lite::outcome_future (threading/outcome_future.hpp) -- get() is
    /// noexcept, the caller checks has_value()/has_exception() on the
    /// returned outcome<T> instead of catching. Opt-in
    /// (PSI_SWEATER_WITH_OUTCOME, see sweater.cmake).
    template <typename F>
    auto dispatch_outcome( F && work )
    {
        return dispatch_with_promise<result_of<F>>( std::forward<F>( work ), thrd_lite::make_outcome_promise_future<result_of<F>> );
    }
#endif // PSI_SWEATER_HAS_OUTCOME

private:
    // make_pair() returns a promise and its future.
    template <typename T, typename F, typename MakePair>
    auto dispatch_with_promise( F && work, MakePair && make_pair )
    {
        auto pair{ make_pair() };
        if ( !self().fire_and_forget( [ promise = std::move( pair.first ), f = std::forward<F>( work ) ]() mutable noexcept { thrd_lite::detail::set_result_of<T>( promise, f ); } ) ) [[ unlikely ]]
        {
            pair = make_pair(); // the first promise is gone with the work
            pair.first.set_exception( std::make_exception_ptr( std::bad_alloc() ) );
        }
        return std::move( pair.second );
    }

    Shop & self() noexcept { return static_cast<Shop &>( *this ); }
}; // class with_dispatch

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
