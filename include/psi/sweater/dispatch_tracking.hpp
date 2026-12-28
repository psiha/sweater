////////////////////////////////////////////////////////////////////////////////
/// Process-wide in-flight work counter for psi::sweater shops.
///
/// Every `fire_and_forget` / `fire_with_after` increments before the work is
/// queued and decrements after the work functor returned (on the worker thread,
/// or on the loop thread after the libuv after-callback). The count is therefore
/// never zero while fired work is queued or runs, including work that is fired
/// by work that is still running: a program can wait for all of it, e.g. before
/// it destroys what the work uses, without counting its items itself.
////////////////////////////////////////////////////////////////////////////////
#pragma once
//------------------------------------------------------------------------------
#include "threading/hardware_concurrency.hpp"
#include "threading/steady_deadline.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <thread>
//------------------------------------------------------------------------------
namespace psi::sweater::detail
{
//------------------------------------------------------------------------------

// On a cache line of its own: every fired item writes the counter twice, from
// two threads, and whatever shares its line is taken from both each time. Left
// to the linker it lands among the read-mostly globals of the pools (e.g. the
// spin counts every worker reads when it runs out of work), and which of them
// it lands next to changes with the sizes of unrelated objects.
#ifdef _MSC_VER
#   pragma warning( push )
#   pragma warning( disable : 4324 ) // padded to the alignment, which is the point
#endif
struct alignas( thrd_lite::destructive_interference_size ) in_flight_counter
{
    std::atomic<std::size_t> value{ 0 };
};
#ifdef _MSC_VER
#   pragma warning( pop )
#endif

inline in_flight_counter g_in_flight;

inline void in_flight_inc() noexcept
{
    g_in_flight.value.fetch_add( 1, std::memory_order_acq_rel );
}

inline void in_flight_dec() noexcept
{
    g_in_flight.value.fetch_sub( 1, std::memory_order_acq_rel );
}

[[ nodiscard ]] inline std::size_t in_flight_count() noexcept
{
    return g_in_flight.value.load( std::memory_order_acquire );
}

/// Spin until no sweater work is in flight, or `timeout` elapses.
[[ nodiscard ]] inline bool wait_until_idle(
    std::chrono::steady_clock::duration timeout = std::chrono::minutes{ 5 }
) noexcept
{
    auto const deadline{ thrd_lite::steady_deadline( timeout ) };
    while ( in_flight_count() != 0 )
    {
        if ( std::chrono::steady_clock::now() >= deadline )
        {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

//------------------------------------------------------------------------------
} // namespace psi::sweater::detail
//------------------------------------------------------------------------------
