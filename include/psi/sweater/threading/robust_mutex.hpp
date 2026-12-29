////////////////////////////////////////////////////////////////////////////////
///
/// \file robust_mutex.hpp
/// ----------------------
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
#include <chrono>
#include <cstdint>

#ifdef _WIN32
#include <atomic>
#else
#include <pthread.h>
#endif

// PSI_THRD_LITE_HAS_ROBUST_MUTEX: does robust_mutex exist on this platform?
// Only the kernel can tell that the owner of a lock died, so robust_mutex is
// built on the system's own owner aware lock:
//  - Linux (glibc, musl) and FreeBSD: a pthread mutex with
//    PTHREAD_PROCESS_SHARED and PTHREAD_MUTEX_ROBUST. glibc and musl implement
//    it as a robust futex: the kernel walks the dead thread's robust list and
//    hands the lock to a waiter with FUTEX_OWNER_DIED. A futex based primitive
//    of this library cannot join that list, because the C library owns the
//    one robust list a thread has.
//  - Windows: a named kernel mutex, which the kernel abandons when its owner
//    dies, plus a held flag in the shared state for the case where nobody else
//    had the mutex open (then the kernel destroys it with its owner).
//  - Not on Android (bionic has no robust mutexes), Apple (no robust mutexes,
//    and __ulock's owner aware locks identify the owner by a thread port that
//    only means something inside one process) and Emscripten.
#if defined( _WIN32 ) || defined( __FreeBSD__ ) || ( defined( __linux__ ) && !defined( __ANDROID__ ) )
#   define PSI_THRD_LITE_HAS_ROBUST_MUTEX 1
#else
#   define PSI_THRD_LITE_HAS_ROBUST_MUTEX 0
#endif
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

enum class lock_status : std::uint8_t
{
    acquired,        // the caller holds the lock
    owner_died,      // the caller holds the lock, but the previous owner died while it held it, so the data it protects may be half updated:
                     // repair it and call make_consistent() before unlock(), or the lock becomes not_recoverable for everybody
    not_recoverable, // the caller does not hold the lock: an earlier owner_died holder unlocked without make_consistent()
    busy             // try_lock or try_lock_for: the caller did not get the lock, because somebody else held it for the whole timeout or
                     // the calling thread holds it already (the lock is not recursive)
};

#if PSI_THRD_LITE_HAS_ROBUST_MUTEX

// A mutual exclusion lock that lives in memory shared between processes and
// reports an owner that died while it held the lock. It always is process
// shared, with the contract of futex.hpp's sharing::process_shared: one
// process constructs it in the mapped segment before the others use it, and
// it holds no address and no handle of any one process, so every process may
// map it at a different address.
//
// It is not a std Lockable on purpose: lock() returns a lock_status that the
// caller must look at, and std::lock_guard would ignore an owner_died.
//
// Cost: on Linux an uncontended lock and unlock is an atomic operation each,
// as for any glibc mutex. On Windows every lock opens the named kernel mutex
// and waits on it, and every unlock releases and closes it: a few system
// calls per lock, so use it where an owner can die, not on hot paths.
class robust_mutex
{
public:
     robust_mutex(                     ) noexcept;
    ~robust_mutex(                     ) noexcept;
     robust_mutex( robust_mutex const & ) = delete;

    [[ nodiscard ]] lock_status lock        (                                  ) noexcept;
    [[ nodiscard ]] lock_status try_lock    (                                  ) noexcept;
    // The timeout runs on a monotonic clock where the system offers a
    // monotonic timed lock (glibc 2.30 and later, Windows), otherwise on the
    // realtime clock.
    [[ nodiscard ]] lock_status try_lock_for( std::chrono::nanoseconds timeout ) noexcept;

    void unlock         () noexcept;
    // After owner_died: the protected data is repaired and the lock may be
    // used again after unlock().
    void make_consistent() noexcept;

private:
#ifdef _WIN32
    lock_status acquire( unsigned long milliseconds ) noexcept;
    void        release(                            ) noexcept;

    std::uint64_t              name_        ; // names the kernel mutex (windows/kernel_object_name.hpp)
    std::uint64_t              owner_handle_; // the owner's handle of the kernel mutex: meaningful only to the owner, inside its own process
    std::atomic<std::uint32_t> state_       ; // held, inconsistent and not recoverable bits (windows/robust_mutex.cpp)
    std::atomic<std::uint32_t> owner_thread_; // the system wide id of the owner's thread
#else
    pthread_mutex_t mutex_;
#endif
}; // class robust_mutex

#endif // PSI_THRD_LITE_HAS_ROBUST_MUTEX

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
