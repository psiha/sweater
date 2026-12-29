////////////////////////////////////////////////////////////////////////////////
///
/// \file first_exception.hpp
/// -------------------------
///
/// (c) Copyright Domagoj Saric 2026.
///
/// SPDX-License-Identifier: MIT
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
#include <atomic>
#include <exception>
//------------------------------------------------------------------------------
namespace psi::sweater::detail
{
//------------------------------------------------------------------------------

// The first exception that a call of the work of a spread throws. Work that
// cannot throw needs none of this, so it gets an empty record.
template <bool work_may_throw>
struct first_exception
{
    static void rethrow() noexcept {}
}; // struct first_exception

template <>
struct first_exception<true>
{
    // Called from a catch block. Only the first caller keeps its exception.
    void record() noexcept
    {
        if ( !taken.exchange( true, std::memory_order_relaxed ) )
            exception = std::current_exception();
    }

    void rethrow() const
    {
        if ( exception ) [[ unlikely ]]
            std::rethrow_exception( exception );
    }

    std::atomic<bool>  taken{ false };
    std::exception_ptr exception; // written by the thread that took the record, read after the spread
}; // struct first_exception<true>

//------------------------------------------------------------------------------
} // namespace psi::sweater::detail
//------------------------------------------------------------------------------
