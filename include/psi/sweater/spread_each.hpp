////////////////////////////////////////////////////////////////////////////////
///
/// \file spread_each.hpp
/// ---------------------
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
#pragma once
//------------------------------------------------------------------------------
#include "spread_chunked.hpp" // iterations_t

#include <boost/assert.hpp>

#include <algorithm>
#include <atomic>
#include <concepts>
#include <cstdint>
#include <exception>
#include <type_traits>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

/// The default part scope of spread_each: runs the part and nothing else.
struct run_part_directly
{
    template <typename Run>
    void operator()( Run const & run ) const noexcept { run(); }
};

namespace detail::each
{
    // The first exception that a call of the work throws. Work that cannot
    // throw needs none of this, so it gets an empty record.
    template <bool work_may_throw>
    struct failure_record
    {
        void rethrow() const noexcept {}
    };

    template <>
    struct failure_record<true>
    {
        std::atomic<bool>  taken{ false };
        std::exception_ptr exception; // written by the thread that took the record, read after the join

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
    };

    template <typename Work>
    constexpr bool nothrow_work{ noexcept( std::declval<Work &>()( iterations_t{} ) ) };
} // namespace detail::each

/// Calls <VAR>work</VAR>( i ) once for every i in [0, <VAR>count</VAR>) on
/// the threads of <VAR>shop</VAR> and on the calling thread, and returns when
/// every call has returned.
///
/// \details Indices are handed out one at a time, in increasing order, from
/// one counter that every thread shares (like OpenMP's schedule(dynamic,1) or
/// oneTBB with a grain of 1). A caller that knows the costs of its items can
/// put the most expensive first, and the cheap ones then fill in around them
/// at the end. This suits a few items of very different costs. For many cheap
/// items, spread_the_sweat, which hands out ranges, costs less per item.
///
/// The work runs in parts, at most as many as the shop has workers. A part
/// claims and runs indices until none is left.
///
/// A throw from <VAR>work</VAR> does not stop the loop: every index still
/// runs. When all the calls have returned, spread_each rethrows the first
/// exception that was caught and destroys the others. Which exception that
/// is depends on timing when several calls throw. For work that cannot throw,
/// spread_each is noexcept, it has no code for exceptions, and the loop does
/// one atomic add and one call per index.
///
/// <VAR>part_scope</VAR>( run ) wraps every part: it may set something up
/// on the thread that runs the part, must call run() once, and may undo the
/// setup after it. run() returns how many indices the part started. Use it to
/// carry the caller's context into the part, for example a thread-local value
/// that the work reads. It wraps parts and not threads, because the calling
/// thread runs parts too, and a thread waiting for a spread of its own may run
/// a part of another call in the middle of one of its own parts. The part
/// scope is called concurrently from several threads, and must be noexcept.
///
/// <VAR>work</VAR> may call spread_each again. Each call has its own
/// counter and its own exception, so a throw in a nested loop comes out of
/// the outer item like any other throw.
///
/// What spread_the_sweat requires of its work applies here as well: the work
/// cannot rely on thread-local state of the caller (other than what the part
/// scope puts in place), and must not take a lock the caller holds.
template <typename Shop, typename Work, typename PartScope = run_part_directly>
requires std::is_invocable_v<Work &, iterations_t>
void spread_each( Shop & shop, iterations_t const count, Work && work, PartScope && part_scope = {} )
    noexcept( detail::each::nothrow_work<Work> )
{
    if ( count == 0 )
        return;

    // 64 bits, so that the claims made after the indices run out (a part
    // claims once more) cannot wrap the counter, whatever the count.
    std::atomic<std::uint64_t> next{ 0 };

    detail::each::failure_record<!detail::each::nothrow_work<Work>> failure;

    auto const run_part
    {
        [ & ]() noexcept -> iterations_t
        {
            iterations_t ran{ 0 };
            for ( ;; )
            {
                auto const claimed{ next.fetch_add( 1, std::memory_order_relaxed ) };
                if ( claimed >= count )
                    break;
                ++ran;
                if constexpr ( detail::each::nothrow_work<Work> )
                {
                    work( static_cast<iterations_t>( claimed ) );
                }
                else
                {
                    try
                    {
                        work( static_cast<iterations_t>( claimed ) );
                    }
                    catch ( ... )
                    {
                        failure.record();
                    }
                }
            }
            return ran;
        }
    };

    auto const part
    {
        [ &run_part, &part_scope ]( iterations_t /*begin*/, iterations_t /*end*/ ) noexcept
        {
            [[ maybe_unused ]] bool ran{ false };
            auto const run
            {
                [ & ]() noexcept -> iterations_t
                {
                    BOOST_ASSERT_MSG( !ran, "A part scope must run its part once." );
                    ran = true;
                    return run_part();
                }
            };
            static_assert( noexcept( part_scope( run ) ), "A part scope must be noexcept." );
            part_scope( run );
            BOOST_ASSERT_MSG( ran, "A part scope must run its part once." );
        }
    };

    // Every part claims indices until none is left, so more parts than the
    // threads that can run them at once would add nothing. One part runs
    // on the caller, without a spread.
    auto const parts{ std::min<iterations_t>( count, static_cast<iterations_t>( shop.number_of_workers() ) ) };
    if ( parts <= 1 )
        part( 0, count );
    else
        shop.spread_the_sweat( parts, part );

    failure.rethrow();
}

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
