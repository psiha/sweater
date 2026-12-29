////////////////////////////////////////////////////////////////////////////////
///
/// \file rw_lock.hpp
/// -----------------
///
/// (c) Copyright Domagoj Saric.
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
#ifdef _WIN32
#   include "windows/rw_mutex.hpp"
#else
#   include "posix/rw_mutex.hpp"
#endif

#include <psi/sweater/detail/config.hpp>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

// RAII read guard, templated on the mutex type so a single definition serves both the
// non-recursive rw_mutex (`ro_lock`) and the reentrant rrw_mutex (`rro_lock`, see
// rrw_mutex.hpp). It stores Mutex* (not rw_mutex*) so acquire_ro/release_ro dispatch to
// the most-derived overrides -- a base rw_mutex* would slice past rrw_mutex's reentrant
// ones. The ctor forwards the mutex's own exception specification: plain noexcept for
// the non-recursive rw_mutex, may-throw-on-bad-alloc for the reentrant rrw_mutex (whose
// acquire_ro allocates to track the hold).
template <class Mutex>
class PSI_SWEATER_TRIVIAL_ABI basic_ro_lock
{
public:
    constexpr basic_ro_lock() noexcept = default;
    basic_ro_lock( Mutex & mutex ) noexcept( noexcept( mutex.acquire_ro() ) ) : p_mutex_{ &mutex } {                 p_mutex_->acquire_ro(); }
   ~basic_ro_lock(              ) noexcept                                          { if ( p_mutex_ ) p_mutex_->release_ro(); }
    basic_ro_lock( basic_ro_lock const &  ) = delete;
    basic_ro_lock( basic_ro_lock && other ) noexcept : p_mutex_{ std::exchange( other.p_mutex_, nullptr ) } {}

    basic_ro_lock & operator=( basic_ro_lock && other ) noexcept
    {
        basic_ro_lock moved{ std::move( other ) }; // releases the lock held so far
        std::swap( p_mutex_, moved.p_mutex_ );
        return *this;
    }

private:
    Mutex * p_mutex_{};
}; // class basic_ro_lock

using ro_lock = basic_ro_lock<rw_mutex>;

// writer_preferring_rw_mutex: rw_mutex's default ctor already IS writer-preferring
// (unchanged, pre-existing name and behaviour) -- this alias exists purely so callers
// that want to name the preference explicitly (symmetric with reader_preferring_rw_mutex,
// rrw_mutex.hpp) can, without a second type to keep in sync with the first.
using writer_preferring_rw_mutex = rw_mutex;


// RAII write guard. Deliberately NOT templated: acquire_rw/release_rw are non-
// recursive and identical for every rw_mutex-derived type regardless of preference
// (writer_preferring_rw_mutex IS rw_mutex; reader_preferring_rw_mutex and rrw_mutex
// both derive from it and add no write-side overrides) -- a plain rw_mutex& parameter
// accepts all of them by ordinary base-reference binding, same as it already did for
// rrw_mutex before reader_preferring_rw_mutex existed.
class PSI_SWEATER_TRIVIAL_ABI rw_lock
{
public:
    constexpr rw_lock() noexcept = default;
    rw_lock( rw_mutex & mutex ) noexcept : p_mutex_{ &mutex } {                 p_mutex_->acquire_rw(); }
   ~rw_lock(                  ) noexcept                      { if ( p_mutex_ ) p_mutex_->release_rw(); }
    rw_lock( rw_lock const &  ) = delete;
    rw_lock( rw_lock && other ) noexcept : p_mutex_{ std::exchange( other.p_mutex_, nullptr ) } {}

    rw_lock & operator=( rw_lock && other ) noexcept
    {
        rw_lock moved{ std::move( other ) }; // releases the lock held so far
        std::swap( p_mutex_, moved.p_mutex_ );
        return *this;
    }

private:
    rw_mutex * p_mutex_{};
}; // class rw_lock

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
