////////////////////////////////////////////////////////////////////////////////
///
/// \file with_lock.hpp
/// -------------------
///
/// Calls a function while a mutex is locked.
///
/// Copyright (c) Domagoj Saric 2026.
///
/// SPDX-License-Identifier: MIT
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once

#include <boost/config.hpp>

#include <concepts>
#include <functional>
#include <mutex>
#include <type_traits>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

/// What std::scoped_lock takes: any mutex, a monitor, a std::unique_lock, a
/// lock of your own.
template <typename T>
concept basic_lockable = requires( T & lockable ) { lockable.lock(); lockable.unlock(); };

namespace detail
{
    template <typename Action, typename ... Args>
    struct result_under_lock { using type = std::invoke_result_t<Action, Args...>; };
    // std::invoke gives a reference to the member, which the caller would read after the unlock.
    template <typename Action, typename ... Args>
    requires( std::is_member_object_pointer_v<std::remove_cvref_t<Action>> )
    struct result_under_lock<Action, Args...> { using type = std::remove_cvref_t<std::invoke_result_t<Action, Args...>>; };
} // namespace detail

/// Calls action( args... ) as std::invoke does, with the lockable locked, and
/// gives what the call returns:
///     auto const id  { with_lock( mutex_, [ & ] { return next_id_++; } ) };
///     auto const last{ with_lock( mutex_, &log::last_id, this ) }; // a member function
///     auto const size{ with_lock( mutex_, &log::size_  , this ) }; // a copy of a data member
///
/// The arguments are evaluated before the lock is taken: guarded state goes in
/// as an object to call on or as a reference, never as a value read for the call.
///
/// For a few statements amid others, or a single call. A function that holds
/// the lock until it returns reads better with a std::scoped_lock.
template <basic_lockable Lockable, typename Action, typename ... Args>
requires( std::invocable<Action, Args...> )
BOOST_FORCEINLINE // Clang at -Os does not inline a call with a member pointer
typename detail::result_under_lock<Action, Args...>::type with_lock( Lockable & lockable, Action && action, Args && ... args )
    noexcept( noexcept( lockable.lock() ) && std::is_nothrow_invocable_r_v<typename detail::result_under_lock<Action, Args...>::type, Action, Args...> )
{
    std::scoped_lock const lock{ lockable };
    return std::invoke( std::forward<Action>( action ), std::forward<Args>( args )... );
}

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
