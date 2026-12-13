////////////////////////////////////////////////////////////////////////////////
///
/// \file bulk_scheduler.hpp
/// ------------------------
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
#include <cstdint>
//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

/// A scheduler with the shape of the C++26 std::execution::bulk: `bulk( n, f )`
/// calls f( i ) once for every i in [0, n), from the shop's workers and the
/// calling thread, and returns when all calls have returned (the synchronous
/// form of `sync_wait( bulk( schedule( sch ), n, f ) )`).  f must be noexcept.
/// Shop is anything with `spread_the_sweat( n, work )` (psi::sweater::shop).
/// A thin layer over shop::spread_the_sweat: the iteration ranges it hands out
/// are looped over inline, there is no type erasure and no allocation.
///
/// Library code takes any such scheduler as a template parameter, so a
/// std::execution scheduler can replace this one once the standard libraries
/// ship it.
template <typename Shop>
class bulk_scheduler
{
public:
    explicit bulk_scheduler( Shop & shop ) noexcept : shop_{ &shop } {}

    template <typename F>
    void bulk( std::uint32_t const n, F && f ) const noexcept
    {
        static_assert( noexcept( f( n ) ), "F must be noexcept" );
        shop_->spread_the_sweat( n, [ &f ]( std::uint32_t const begin, std::uint32_t const end ) noexcept
        {
            for ( auto i{ begin }; i < end; ++i )
                f( i );
        } );
    }

private:
    Shop * shop_;
}; // class bulk_scheduler

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
