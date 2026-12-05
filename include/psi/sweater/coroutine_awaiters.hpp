////////////////////////////////////////////////////////////////////////////////
///
/// \file coroutine_awaiters.hpp
/// ----------------------------
///
/// The coroutine side that does not depend on how a shop schedules its work:
/// everything here is built on one primitive that every shop offers,
/// `submit_raw`.
///
/// `shop.template submit_raw<fn>( ctx )` queues one call of `fn( ctx )` on the
/// shop and returns whether it did. `fn` is a template argument (not a runtime
/// pointer) because the native pools take a bare function and one pointer of
/// context: with the function known at compile time, a pointer-sized context
/// is all that has to travel and nothing is allocated. When it returns false
/// the call was not queued and `fn` has not run and will not run: the caller
/// carries on by itself (a coroutine simply continues where it is). A shop
/// without worker threads always returns false.
/// \note Whether the call is counted by wait_until_idle() is up to the shop;
/// code that has to know when its work is over must observe that itself.
///
/// Copyright (c) Domagoj Saric 2025 - 2026.
///
/// Use, modification and distribution is subject to the Boost Software
/// License, Version 1.0. (See accompanying file LICENSE_1_0.txt or copy at
/// http://www.boost.org/LICENSE_1_0.txt)
///
/// For more information, see http://www.boost.org
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
#include <concepts>
#include <coroutine>
//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

namespace coroutines
{
    /// A call that does nothing: the stand-in that raw_submitter checks a
    /// shop's submit_raw with.
    inline void no_call( void * ) noexcept {}

    /// What an awaiting coroutine's resumption calls.
    inline void resume_coroutine( void * const handle_address ) noexcept
    {
        std::coroutine_handle<>::from_address( handle_address ).resume();
    }
} // namespace coroutines

/// What a shop has to offer to the coroutine awaiters: see the file comment.
template <typename Shop>
concept raw_submitter = requires( Shop & shop, void * context )
{
    { shop.template submit_raw<&coroutines::no_call>( context ) } noexcept -> std::same_as<bool>;
};
/// Moves the awaiting coroutine onto the shop: `co_await shop.schedule()`
/// returns on one of the shop's workers. It queues one call that resumes the
/// coroutine, so nothing is allocated (a coroutine handle is one pointer). The
/// coroutine stays on the calling thread, and does not suspend, when the item
/// cannot be queued, which is always the case for a shop without workers.
/// \note After the co_await the coroutine may run on another thread. A value
/// read from a thread-local variable before it, or a lock taken before it,
/// belongs to the thread the coroutine left.
// (Shop is checked against raw_submitter where it is used: a shop names this
// type inside its own class, where it is not complete yet.)
template <typename Shop>
struct schedule_awaiter
{
    static constexpr bool await_ready() noexcept { return false; }
    // Once the call is queued a worker may resume (and finish, and destroy)
    // the coroutine before this returns, so nothing here reads the awaiter
    // after the call is queued.
    bool await_suspend( std::coroutine_handle<> const awaiting ) const noexcept
    {
        static_assert( raw_submitter<Shop> );
        return shop.template submit_raw<&coroutines::resume_coroutine>( awaiting.address() );
    }
    static void await_resume() noexcept {}

    Shop & shop;
}; // struct schedule_awaiter

/// The coroutine members of a shop that builds them on submit_raw(): the
/// shop derives from this (see the file comment).
template <typename Shop>
class with_schedule
{
public:
    /// `co_await shop.schedule()` resumes the coroutine on one of the shop's
    /// workers (see schedule_awaiter).
    [[ nodiscard ]] schedule_awaiter<Shop> schedule() noexcept { return { static_cast<Shop &>( *this ) }; }
}; // class with_schedule

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
