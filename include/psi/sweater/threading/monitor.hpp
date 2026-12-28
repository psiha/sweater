////////////////////////////////////////////////////////////////////////////////
///
/// \file monitor.hpp
/// -----------------
///
/// A mutex and the condition variable that announces changes to the state the
/// mutex guards, as one object.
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

#include "condvar.hpp"
#include "mutex.hpp"
#include "with_lock.hpp"

#include <boost/assert.hpp>

#include <chrono>
#include <mutex>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

/// Lock it like a mutex: std::scoped_lock or with_lock() to read or change the guarded state,
/// monitor::lock_t (a std::unique_lock) to wait. A waiter waits for a condition
/// on the guarded state; the condition is checked with the lock held, at once
/// and again after every wake-up (a wake-up can be spurious). Whoever changes
/// that state does so under the lock and then calls notify_all(), or does both
/// with change(). A waiter that destroys the monitor once it has seen the change
/// needs the notification under the lock, too, as change() does it: after the
/// unlock it could come when the monitor is gone.
///
/// Built on thrd_lite::mutex and thrd_lite::condition_variable, so it works
/// on every backend they do. Nothing here throws: a wait is noexcept when its
/// condition is. Timed waits measure against the steady clock.
class monitor
{
public:
    using lock_t     = std::unique_lock<monitor>;
    using clock_t    = std::chrono::steady_clock;
    using deadline_t = clock_t::time_point;

    void lock    () noexcept { mutex_.lock    (); }
    void unlock  () noexcept { mutex_.unlock  (); }
    bool try_lock() noexcept { return mutex_.try_lock(); }

    /// Waits until done() is true.
    template <typename Done>
    void wait( [[ maybe_unused ]] lock_t & lock, Done && done ) noexcept( noexcept( done() ) )
    {
        BOOST_ASSERT_MSG( lock.owns_lock() && ( lock.mutex() == this ), "a wait holds this monitor's lock" );
        while ( !done() )
            changed_.wait( mutex_ );
    }

    /// Waits until done() is true or the deadline passes. Returns the last
    /// value of done(): false only when the deadline passed first.
    template <typename Done>
    bool wait_until( [[ maybe_unused ]] lock_t & lock, deadline_t const deadline, Done && done ) noexcept( noexcept( done() ) )
    {
        BOOST_ASSERT_MSG( lock.owns_lock() && ( lock.mutex() == this ), "a wait holds this monitor's lock" );
        return changed_.wait_until( mutex_, deadline, std::forward<Done>( done ) );
    }

    /// Waits until done() is true or the limit passes. Returns as wait_until() does.
    template <typename Rep, typename Period, typename Done>
    bool wait_for( lock_t & lock, std::chrono::duration<Rep, Period> const limit, Done && done ) noexcept( noexcept( done() ) )
    {
        return wait_until( lock, clock_t::now() + std::chrono::ceil<clock_t::duration>( limit ), std::forward<Done>( done ) );
    }

    /// Wakes every waiter to check its condition again.
    void notify_all() noexcept { changed_.notify_all(); }
    /// Wakes one waiter: for a monitor that only one thread ever waits on.
    void notify_one() noexcept { changed_.notify_one(); }

    /// Changes the guarded state with apply() and wakes every waiter, both under the
    /// lock: a waiter may destroy the monitor as soon as it sees the change.
    template <typename Apply>
    void change( Apply && apply ) noexcept( noexcept( apply() ) )
    {
        std::scoped_lock const lock{ mutex_ };
        apply();
        changed_.notify_all();
    }

private:
    mutex              mutex_  ;
    condition_variable changed_;
}; // class monitor

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
