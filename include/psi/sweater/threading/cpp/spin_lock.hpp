////////////////////////////////////////////////////////////////////////////////
///
/// \file spin_lock.hpp
/// -------------------
///
/// (c) Copyright Domagoj Saric 2016 - 2021.
///
/// SPDX-License-Identifier: MIT
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
#include <atomic>
#include <cstdint>

#if defined( _MSC_VER ) && !defined( __clang__ )
#include <intrin.h>
#endif
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

namespace detail
{
    template <typename T> void  overflow_checked_add( std::atomic<T> &, T value ) noexcept;
    template <typename T> void  overflow_checked_inc( std::atomic<T> &          ) noexcept;
    template <typename T> void underflow_checked_dec( std::atomic<T> &          ) noexcept;
} // namespace detail

// Tells the CPU that this is a round of a spin.
// ARM64EC also defines the x86-64 macros, so the ARM branches come first.
// Arm gets yield: isb makes a spin step 20 to 27 times longer, and at the
// same spin duration it brings no clear gain (see docs/platforms.md).
inline void cpu_relax() noexcept
{
#if defined( __aarch64__ ) || defined( __arm__ ) || ( defined( _M_ARM64EC ) && defined( __clang__ ) )
    asm volatile( "yield" ::: "memory" );
#elif defined( _M_ARM64 ) || defined( _M_ARM64EC )
    __yield();
#elif defined( __x86_64__ ) || defined( __i386__ )
    __builtin_ia32_pause();
#elif defined( _M_X64 ) || defined( _M_IX86 )
    _mm_pause();
#else
    std::atomic_signal_fence( std::memory_order_seq_cst );
#endif
}

// cpu_relax() in a call, which makes the step of a spin longer (on ARM most of it).
void nop() noexcept;
void nops( std::uint8_t count ) noexcept;

class spin_lock
{
public:
    spin_lock(                   ) noexcept = default;
    spin_lock( spin_lock const & ) = delete;

    void lock    () noexcept;
    bool try_lock() noexcept;
    void unlock  () noexcept;

private:
    std::atomic_flag flag_{};
}; // class spin_lock

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
