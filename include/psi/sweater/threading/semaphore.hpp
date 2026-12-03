////////////////////////////////////////////////////////////////////////////////
///
/// \file semaphore.hpp
/// -------------------
///
/// (c) Copyright Domagoj Saric 2016 - 2021.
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
#include "futex.hpp"
#include "hardware_concurrency.hpp"

#include <atomic>
#include <cstdint>
#include <type_traits>

// Backend selection: futex wherever psi::thrd_lite::futex has a backend
// (macOS included, through __ulock -- the same shipping decision already made
// for the barrier), condvar only on Apple's embedded OSes (no futex backend
// at all there -- see futex.hpp) or when forced for A/B runs
// (PSI_SWEATER_FORCE_CONDVAR_SEMAPHORE, the sweater.cmake knob).
//
// History of this selection: an EARLIER futex protocol (single futex word
// carrying the token count, gated by an approximate waiters_ count) measured
// ~1.6x SLOWER than the condvar impl on Apple Silicon and Apple was
// condvar-backed for a while on that basis. Root-causing showed the loss was
// protocol accounting, not primitive cost: waiters_ overcounted sleepers (a
// woken worker stayed registered across its whole wake -> retry ->
// lose-the-token-race -> re-park window), so ~92% of the bench's fire
// signals paid a wake syscall vs ~23% reaching pthread_cond_signal under the
// condvar's exact, mutex-serialized bookkeeping. (It was neither a
// no-waiter-fast-path difference -- both impls skipped the syscall with no
// waiter registered -- nor __ulock_wake's lack of an exact wake count: a
// wake_one-loop variant measured the same as ULF_WAKE_ALL.) The current
// futex protocol (futex_semaphore.cpp) transcribes the condvar's exact
// sleeper accounting lock-free, dropping the wake-syscall rate to the
// condvar's ~1/4 level and measuring ~15% FASTER fire ops than the condvar
// on Apple Silicon (with matching ~3.5x wake-syscall reduction on Linux).
#include "futex.hpp" // PSI_THRD_LITE_HAS_FUTEX
#if !PSI_THRD_LITE_HAS_FUTEX || defined( PSI_SWEATER_FORCE_CONDVAR_SEMAPHORE )
#define PSI_SWEATER_CONDVAR_SEMAPHORE 1
#include "condvar.hpp"
#include "mutex.hpp"

#include <mutex>
#else
#define PSI_SWEATER_CONDVAR_SEMAPHORE 0
#endif
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

#ifdef PSI_SWEATER_SEMA_STATS
// What every semaphore of the process counted so far (A/B instrumentation):
// signals, signals that had to wake a sleeping thread, and sleeps.
struct semaphore_stats { std::uint64_t signals, wakes, parks; };
semaphore_stats semaphore_stats_so_far() noexcept;
#endif // PSI_SWEATER_SEMA_STATS

// How often wait( spin_count ) yields the core while it spins (0: never).
// A thread that spins for a token holds its core all that time. When the
// machine has more runnable threads than cores, the threads that wait for
// that core can be the very ones the spinner waits for: a worker that was
// woken for a spread, or a helper that has claimed a piece, and they can
// wait until the spinner gives up and sleeps. On a 32 thread AMD Zen 5 machine
// beside 16 busy threads this made spreads from a sleeping pool wait one spin
// window (about 40 us with 300 rounds, 130 us with 1000) in most repetitions.
// A spinner therefore yields its core now and then, which costs a system call
// when nothing else waits for the core. On x86 a round lasts 0.07 to 0.3 us
// (eight pause instructions); on Arm a round lasts a few nanoseconds and the
// whole spin about as long as one yield, so there the spin does not yield
// (see docs/spread.md, "Waking a sleeping pool").
#if ( defined( __x86_64__ ) || defined( __i386__ ) || defined( _M_X64 ) || defined( _M_IX86 ) ) && !defined( _M_ARM64EC )
// TODO: the yield is measured on Linux (AMD and Intel servers) only. Beside
//       busy threads it makes nested spreads 7 to 15% slower and a spinning
//       pool of 20 us items up to 18% slower, in exchange for 33 to 65% lower
//       99th percentiles. On Windows and macOS nothing is measured; their
//       yield calls cost differently (SwitchToThread, sched_yield). Two
//       things could remove the cost: yield after a fixed time instead of a
//       fixed round count, so that slow and fast cores yield equally often,
//       and yield only while other threads wait for the core, which no
//       portable call tells us today. The period of 32 rounds is also not
//       tuned for 300 spin rounds on every CPU (100 kept the costs and lost
//       part of the gain on AMD).
inline constexpr std::uint32_t spin_rounds_per_yield{ 32 };
#else
inline constexpr std::uint32_t spin_rounds_per_yield{ 0 };
#endif

#if PSI_THRD_LITE_HAS_FUTEX || PSI_THRD_LITE_HAS_SHARED_FUTEX ////////////////

// The futex semaphore (futex_semaphore.cpp). Sharing: process_shared places
// it in memory shared between processes (futex.hpp has the contract). A
// process that dies while it waits in debt keeps that debt: the semaphore
// then runs one token short, and every later token reaches a waiter through
// the wake credits rather than through the token fast path.
template <sharing Sharing>
class basic_futex_semaphore
{
public:
    basic_futex_semaphore() noexcept = default;
#ifndef NDEBUG
   ~basic_futex_semaphore() noexcept;
#endif // !NDEBUG

    void signal( hardware_concurrency_t count = 1 ) noexcept;

    void wait(                          ) noexcept;
    void wait( std::uint32_t spin_count ) noexcept;

    // Approximate signaled-but-unconsumed token count (negative: that many
    // waiters in debt/parked) -- a single relaxed load, for load-balancing
    // heuristics (see generic.cpp's next_dispatch_target). Instantly stale;
    // never use for correctness decisions.
    std::int32_t pending() const noexcept { return static_cast<std::int32_t>( value_.load( std::memory_order_relaxed ) ); }

    // Takes a signaled token if one is available, never blocks.
    bool try_wait() noexcept;

private:
    // A worker's semaphore holds one token for every item queued on the worker
    // while the worker runs something else, so the count needs more bits than a
    // worker index. The futex word has the width of a worker index on Windows,
    // and nothing waits on value_, so value_ does not use the futex word's type.
    using token_count_t = std::int32_t;
    // The sleepers of a shared semaphore may come from many processes, more
    // than a worker index counts.
    using sleeper_count_t = std::conditional_t< Sharing == sharing::process_private, hardware_concurrency_t, std::uint32_t >;

    bool try_decrement( token_count_t & last_value ) noexcept;
    // signal()'s part that runs only when a waiter is in debt (old_value < 0)
    void signal_in_debt( token_count_t old_value, hardware_concurrency_t count ) noexcept;

private:
    // Exact sleeper accounting (see futex_semaphore.cpp's design-doc comment):
    // tokens and wake credits are SEPARATE words -- spinners/arrivals contend
    // only on value_, parked workers are woken through credits_ which only the
    // sleep path consumes.
    std::atomic<token_count_t>   value_    = 0    ; // token count; negative = sleepers in debt
    basic_futex<Sharing>         credits_  = { 0 }; // wake credits, consumed only by the sleep path
    std::atomic<sleeper_count_t> sleepers_ = 0    ; // exact count of workers parked (or committed to park) on credits_
}; // class basic_futex_semaphore

#endif // PSI_THRD_LITE_HAS_FUTEX || PSI_THRD_LITE_HAS_SHARED_FUTEX /////////

#if !PSI_SWEATER_CONDVAR_SEMAPHORE

using semaphore = basic_futex_semaphore<sharing::process_private>;

#else // condvar impl for Apple (see above) ///////////////////////////////////

class semaphore
{
public:
    semaphore() noexcept = default;
#ifndef NDEBUG
   ~semaphore() noexcept;
#endif // !NDEBUG

    void signal( hardware_concurrency_t count = 1 ) noexcept;

    void wait(                          ) noexcept;
    void wait( std::uint32_t spin_count ) noexcept;

    // See basic_futex_semaphore::pending.
    std::int32_t pending() const noexcept { return static_cast<std::int32_t>( value_.load( std::memory_order_relaxed ) ); }

    // Takes a signaled token if one is available, never blocks.
    bool try_wait() noexcept;

private:
    std::atomic<std::int32_t> value_      = 0; // atomic to support spin-waits
    hardware_concurrency_t    waiters_    = 0; // to enable detection when notify_all() can be used
    hardware_concurrency_t    to_release_ = 0;
    mutex                     mutex_    ;
    condition_variable        condition_;
}; // class semaphore

#endif // Apple ///////////////////////////////////////////////////////////////

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
