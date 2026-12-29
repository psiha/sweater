//==============================================================================
// Test-only traits of the properties that differ between mutex types and
// platforms.
//
// writer_starvation_unspecified: true for the types built on SRWLOCK
// (rw_mutex and basic_rrw_mutex on Windows). While reads overlap, a waiting writer
// may get in or may be kept out for as long as they do.
//
// admits_reader_with_writer_queued: whether a NEW
// reader (a different thread than the one already holding the read side) is
// admitted once a writer is queued.
//
// reader_preferring_futex_rw_mutex: unconditional true everywhere (its
// admission policy is a fixed CAS condition on the futex state word, see
// futex_rw_mutex.hpp's class doc comment).
//
// reader_preferring_rw_mutex: true only where glibc's NP rwlock-kind
// extensions make it the genuinely reader-preferring OS primitive
// (posix/rw_mutex.hpp). Everywhere else it is rrw_mutex.hpp's basic_rrw_mutex
// -- per-thread hold-collapsing that makes nested SAME-THREAD reads safe, but
// is "still writer-preferring underneath": a queued writer still blocks a new
// reader there. The macro gate is the one rw_mutex_contract_test.cpp checks the types with.
//==============================================================================

#pragma once

#include <psi/sweater/threading/futex_rw_mutex.hpp>
#include <psi/sweater/threading/rrw_mutex.hpp>
#include <psi/sweater/threading/rw_mutex.hpp>

#include <type_traits>

//------------------------------------------------------------------------------
namespace psi::thrd_lite::test
{
//------------------------------------------------------------------------------

#ifdef _WIN32
template <class Mutex>
inline constexpr bool built_on_srwlock{ std::is_base_of_v<rw_mutex, Mutex> };
#else
template <class Mutex>
inline constexpr bool built_on_srwlock{ false };
#endif

template <class Mutex>
struct mutex_traits
{
    static constexpr bool admits_reader_with_writer_queued = false;
    static constexpr bool writer_starvation_unspecified    = built_on_srwlock<Mutex>;
};

template <>
struct mutex_traits<reader_preferring_futex_rw_mutex>
{
    static constexpr bool admits_reader_with_writer_queued = true;
    static constexpr bool writer_starvation_unspecified    = false;
};

#ifdef PTHREAD_RWLOCK_WRITER_NONRECURSIVE_INITIALIZER_NP
template <>
struct mutex_traits<reader_preferring_rw_mutex>
{
    static constexpr bool admits_reader_with_writer_queued = true;
    static constexpr bool writer_starvation_unspecified    = false;
};
#endif

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite::test
//------------------------------------------------------------------------------
