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
#include <algorithm>
#include <atomic>
#include <concepts>
#include <coroutine>
#include <cstdint>
#include <type_traits>
#include <utility>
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

/// The awaitable spread of a shop that has only submit_raw to build it with
/// (GCD, the Windows thread pool, the single-threaded shop; the generic pool
/// has its own): `co_await shop.spread_async( iterations, work )` calls
/// work( begin, end ) for chunks that cover [0, iterations) once and goes on
/// when all of them are done.
///
/// The iterations are cut into at most four chunks per worker. The shop is
/// asked for one call per worker besides the awaiting thread. Those calls and
/// the awaiting thread claim chunks from a shared counter until none is left.
/// No thread waits for another: once the awaiting thread has no chunk left it
/// suspends the coroutine, and whichever participant finishes last resumes it,
/// on its own thread. A call that the shop cannot queue is left out and the
/// others claim its share, so a shop without workers runs everything on the
/// awaiting thread and never suspends. All of the state is in the awaiter, in
/// the frame of the awaiting coroutine.
///
/// \note A queued call uses the awaiter even when no chunk is left for it, so
/// the coroutine resumes only after every queued call has started.
template <typename Shop, typename F>
class [[ nodiscard ]] counted_spread_awaiter
{
public:
    using iterations_t = std::uint32_t;

    counted_spread_awaiter( Shop & shop, iterations_t const iterations, F && work, iterations_t const parallelizable_iterations_count ) noexcept( std::is_nothrow_constructible_v<std::remove_reference_t<F>, F &&> )
        :
        work_      ( std::forward<F>( work ) ),
        shop_      ( shop       ),
        iterations_( iterations )
    {
        auto const workers { static_cast<iterations_t>( shop.number_of_workers() ) };
        auto const parallel{ std::max<iterations_t>( 1, iterations / std::max<iterations_t>( 1, parallelizable_iterations_count ) ) };
        chunks_       = std::min( { iterations, parallel, 4 * workers } );
        participants_ = std::min( chunks_, workers );
    }
    // The queued calls point at the awaiter, which therefore never moves.
    counted_spread_awaiter( counted_spread_awaiter const & ) = delete;
    counted_spread_awaiter & operator=( counted_spread_awaiter const & ) = delete;

    bool await_ready() const noexcept { return iterations_ == 0; }

    bool await_suspend( std::coroutine_handle<> const awaiting ) noexcept
    {
        static_assert( raw_submitter<Shop> );
        awaiting_ = awaiting;
        // Every participant is counted before the first call is queued, so
        // that no call can find itself the last one while others are still to
        // be queued.
        inside_.store( participants_, std::memory_order_relaxed );
        iterations_t queued{ 1 }; // the awaiting thread
        while ( ( queued < participants_ ) && shop_.template submit_raw<&help>( this ) )
            ++queued;
        if ( queued != participants_ ) // never reaches zero: the awaiting thread is still counted
            inside_.fetch_sub( participants_ - queued, std::memory_order_relaxed );
        run_chunks();
        // Suspend unless every call has already left. After this a call may
        // resume (and finish, and destroy) the coroutine: nothing here reads
        // the awaiter any more.
        return !leave();
    }

    static void await_resume() noexcept {}

private:
    static void help( void * const context ) noexcept
    {
        auto & self{ *static_cast<counted_spread_awaiter *>( context ) };
        self.run_chunks();
        if ( self.leave() )
            self.awaiting_.resume();
    }

    // Returns whether the caller was the last participant.
    bool leave() noexcept { return inside_.fetch_sub( 1, std::memory_order_acq_rel ) == 1; }

    void run_chunks() noexcept
    {
        auto const per_chunk{ iterations_ / chunks_ };
        auto const longer   { iterations_ % chunks_ }; // the first chunks take one iteration more
        for ( ;; )
        {
            auto const chunk{ next_chunk_.fetch_add( 1, std::memory_order_relaxed ) };
            if ( chunk >= chunks_ )
                return;
            auto const begin{ chunk * per_chunk + std::min( chunk, longer ) };
            work_( begin, static_cast<iterations_t>( begin + per_chunk + ( chunk < longer ) ) );
        }
    }

    F                         work_; // a reference for an lvalue, the work itself otherwise
    Shop                    & shop_;
    iterations_t              iterations_;
    iterations_t              chunks_      { 0 };
    iterations_t              participants_{ 0 };
    std::atomic<iterations_t> next_chunk_  { 0 };
    std::atomic<iterations_t> inside_      { 0 }; // participants that have not left
    std::coroutine_handle<>   awaiting_    {};
}; // class counted_spread_awaiter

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

/// with_schedule, and the awaitable spread built on submit_raw() (see
/// counted_spread_awaiter). The shop also offers number_of_workers().
template <typename Shop>
class with_counted_awaitables : public with_schedule<Shop>
{
public:
    /// `co_await shop.spread_async( iterations, work )` is spread_the_sweat()
    /// for a coroutine: no thread waits for the spread. <VAR>work</VAR> is kept
    /// by reference when it is an lvalue and moved into the awaiter otherwise.
    /// After the co_await the coroutine may run on another thread.
    template <typename F>
    [[ nodiscard ]] counted_spread_awaiter<Shop, F> spread_async( std::uint32_t const iterations, F && work, std::uint32_t const parallelizable_iterations_count = 1 ) noexcept( std::is_nothrow_constructible_v<std::remove_reference_t<F>, F &&> )
    {
        static_assert( noexcept( work( iterations, iterations ) ), "F must be noexcept" );
        return { static_cast<Shop &>( *this ), iterations, std::forward<F>( work ), parallelizable_iterations_count };
    }
}; // class with_counted_awaitables

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
