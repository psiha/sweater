////////////////////////////////////////////////////////////////////////////////
///
/// \file futex.hpp
/// ---------------
///
/// (c) Copyright Domagoj Saric 2021.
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
#include "hardware_concurrency.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <type_traits>

#ifdef __APPLE__
#include <Availability.h>
#include <TargetConditionals.h>
#endif // Apple

// PSI_THRD_LITE_HAS_FUTEX: does psi::thrd_lite::futex have a real backend on
// this platform? True everywhere except Apple's embedded OSes (iOS/tvOS/
// watchOS/visionOS): the Apple backend (apple/futex.cpp) is built on the
// PRIVATE __ulock_wait/__ulock_wake syscalls, which are tolerated on macOS
// (own-machine software, no review gate) but are grounds for App Store
// rejection on the embedded platforms -- so there the backend does not exist
// at all and futex-backed primitives (futex_barrier, futex_rw_mutex) must not
// be used (barrier.hpp falls back to the condvar-based generic_barrier).
#if defined( __APPLE__ ) && !TARGET_OS_OSX
#define PSI_THRD_LITE_HAS_FUTEX 0
#else
#define PSI_THRD_LITE_HAS_FUTEX 1
#endif

// PSI_THRD_LITE_HAS_SHARED_FUTEX: does basic_futex<sharing::process_shared>
// have a backend on this platform? README.md has the table for every
// primitive.
//  - Linux and Android: FUTEX_WAIT and FUTEX_WAKE without FUTEX_PRIVATE_FLAG.
//    The kernel then identifies the word by the memory object and the offset
//    behind its address, so processes that map the segment at different
//    addresses wait and wake on the same word.
//  - macOS: __ulock_wait and __ulock_wake with UL_COMPARE_AND_WAIT_SHARED,
//    which the kernel also identifies by the memory object.
//  - iOS, tvOS, watchOS and visionOS: the public os_sync_wait_on_address API
//    with its shared flags, when the deployment target guarantees that API
//    (iOS and tvOS 17.4, watchOS 10.4, visionOS 1.1).
//  - Windows: WaitOnAddress works only inside one process, so windows/futex.cpp
//    emulates the shared futex with named kernel semaphores.
//  - Emscripten: no. Processes never share memory there.
#if defined( __EMSCRIPTEN__ )
#   define PSI_THRD_LITE_HAS_SHARED_FUTEX 0
#elif defined( __APPLE__ ) && !TARGET_OS_OSX
#   if   defined( __WATCH_OS_VERSION_MIN_REQUIRED  )
#       define PSI_THRD_LITE_HAS_SHARED_FUTEX ( __WATCH_OS_VERSION_MIN_REQUIRED  >= 100400 )
#   elif defined( __TV_OS_VERSION_MIN_REQUIRED     )
#       define PSI_THRD_LITE_HAS_SHARED_FUTEX ( __TV_OS_VERSION_MIN_REQUIRED     >= 170400 )
#   elif defined( __VISION_OS_VERSION_MIN_REQUIRED )
#       define PSI_THRD_LITE_HAS_SHARED_FUTEX ( __VISION_OS_VERSION_MIN_REQUIRED >=  10100 )
#   elif defined( __IPHONE_OS_VERSION_MIN_REQUIRED )
#       define PSI_THRD_LITE_HAS_SHARED_FUTEX ( __IPHONE_OS_VERSION_MIN_REQUIRED >= 170400 )
#   else
#       define PSI_THRD_LITE_HAS_SHARED_FUTEX 0
#   endif
#else
#   define PSI_THRD_LITE_HAS_SHARED_FUTEX 1
#endif
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

// The sharing policy of the futex and of every primitive built on it.
//
// process_private: the threads of one process use the object. This is the
// default, and its generated code is the same as before the policy existed.
//
// process_shared: the object lives in memory that several processes map (a
// shared memory segment or a MAP_SHARED file mapping), and threads of any of
// those processes use it, each through the address where its own process
// mapped the segment. Such an object holds no pointer and no handle of any one
// process, and its size and layout are fixed by its members. Its contract:
// - Initialisation: exactly one process constructs the object in place (for
//   example with std::construct_at), before any other process uses it. The
//   segment's own protocol publishes that, for example with a ready flag that
//   the other processes wait for.
// - Destruction: one process destroys the object after every process stopped
//   using it. The destructor releases nothing that another process holds, and
//   on Linux and Apple it does nothing at all, so unmapping the segment without
//   destroying the object is also fine.
// - Waits may return spuriously under either policy. Callers recheck their
//   condition after every return, as they already do.
// - Timed waits measure their timeout on a monotonic clock.
// - A process that dies while it waits leaves nothing behind that blocks the
//   other processes. A process that dies while it holds a lock, a semaphore
//   token or a pending barrier arrival takes that with it, because nothing in
//   the futex word says which process holds what. robust_mutex.hpp has the
//   lock that detects a dead owner.
enum class sharing : bool { process_private, process_shared };

namespace detail
{
    // A shared word has the same size on every platform. The private Windows
    // word keeps the width of a worker index.
    template <sharing Sharing>
    using futex_value_t = std::conditional_t
    <
        Sharing == sharing::process_private,
#ifdef _WIN32
        hardware_concurrency_t,
#else
        std::uint32_t,
#endif
        std::uint32_t
    >;
} // namespace detail

// https://www.remlab.net/op/futex-misc.shtml
// https://dept-info.labri.fr/~denis/Enseignement/2008-IR/Articles/01-futex.pdf

template <sharing Sharing>
struct basic_futex : std::atomic<detail::futex_value_t<Sharing>>
{
    using value_type = detail::futex_value_t<Sharing>;

    // Match-any bitset for the bitset-aware overloads below: on backends that support
    // per-waiter-category filtering (Linux FUTEX_WAIT_BITSET/FUTEX_WAKE_BITSET), this
    // value is FUTEX_BITSET_MATCH_ANY (all bits set) -- i.e. "no filtering", identical
    // to the plain (non-bitset) wait/wake semantics. Backends without a bitset concept
    // (Windows WaitOnAddress/WakeByAddress*, Apple __ulock_wait/__ulock_wake, Emscripten)
    // simply ignore the argument -- callers on those backends still compile and behave
    // exactly as before this API was added; the parameter is a Linux-only optimization
    // hook, not a portability requirement.
    static constexpr value_type all_bits = static_cast<value_type>( -1 );

    void wake_one(                                        ) const noexcept;
    void wake    ( hardware_concurrency_t waiters_to_wake ) const noexcept;
    // wake_bitset: like wake_all(), but on backends that support it, only wakes waiters
    // parked via wait_if_equal(value, listen_bits) where (listen_bits & wake_bitset) != 0
    // -- e.g. distinguishing "wake a parked writer" from "wake a parked reader" sharing
    // the same futex word, without waking (and needlessly re-parking) the other
    // category. Defaults to all_bits, i.e. behaviorally identical to wake_all().
    void wake_all( value_type wake_bitset = all_bits ) const noexcept;

    // listen_bits: which wake_bitset values this parked wait should respond to (see
    // wake_all above). Defaults to all_bits, i.e. behaviorally identical to a plain wait.
    void wait_if_equal( value_type desired_value, value_type listen_bits = all_bits ) const noexcept;

    // Like wait_if_equal, but gives up once the timeout elapses. Zero or a
    // negative timeout does not sleep at all. Returns false when the timeout
    // elapsed and true otherwise (a wake, a spurious return or a value that
    // did not match), and the caller rechecks its condition in both cases.
    [[ nodiscard ]] bool wait_if_equal_for( value_type desired_value, std::chrono::nanoseconds timeout, value_type listen_bits = all_bits ) const noexcept;
}; // struct basic_futex

#if defined( _WIN32 )
// Windows has no futex that crosses processes, because WaitOnAddress and
// WakeByAddress* find the waiters of a word by its address inside one process.
// The shared futex therefore counts its waiters next to its word and parks
// them on named kernel semaphores (windows/futex.cpp has the protocol). Every
// process opens a semaphore by its name, which the constructing process draws
// at random, so the object holds no handle and no address.
template <>
struct basic_futex<sharing::process_shared> : std::atomic<std::uint32_t>
{
    using value_type = std::uint32_t;

    static constexpr value_type all_bits = static_cast<value_type>( -1 );

    basic_futex( value_type initial_value = 0 ) noexcept;
    basic_futex( basic_futex const & ) = delete;

    // The bitsets are ignored, as on the private Windows futex. Every wake
    // wakes all waiters that registered before it, because the generation
    // protocol cannot single out some of them.
    void wake_one(                        ) const noexcept;
    void wake    ( hardware_concurrency_t ) const noexcept;
    void wake_all( value_type = all_bits  ) const noexcept;

    void wait_if_equal( value_type desired_value, value_type = all_bits ) const noexcept;
    [[ nodiscard ]] bool wait_if_equal_for( value_type desired_value, std::chrono::nanoseconds timeout, value_type = all_bits ) const noexcept;

private:
    bool wait( value_type desired_value, unsigned long milliseconds ) const noexcept;

    mutable std::atomic<std::uint64_t> waiters_; // the generation (high half) and the number of waiters registered in it (low half)
            std::uint64_t              name_   ; // names this futex's kernel semaphores, together with a generation
}; // struct basic_futex<sharing::process_shared>
#endif // _WIN32

using futex = basic_futex<sharing::process_private>;

static_assert( std::atomic<std::uint32_t>::is_always_lock_free, "a shared futex word must be lock free to be address free" );

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
