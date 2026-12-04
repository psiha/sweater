////////////////////////////////////////////////////////////////////////////////
///
/// \file detail/config.hpp
/// -----------------------
///
/// Compiler and branch-hint utilities for psi::sweater.
/// Include chain: hardware_concurrency.hpp → this file → all sweater headers.
///
/// (c) Copyright Domagoj Saric 2016 - 2025.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------

#include <boost/config_ex.hpp> // BOOST_ASSUME, BOOST_LIKELY/UNLIKELY, BOOST_NOINLINE, ...

// -- Size optimization of cold functions ---------------------------------------
// Only GCC has gnu::optimize; Clang ignores it with a warning.
#if defined( __GNUC__ ) && !defined( __clang__ )
#   define PSI_SWEATER_OPTIMIZE_FOR_SIZE [[gnu::optimize("Os")]]
#else
#   define PSI_SWEATER_OPTIMIZE_FOR_SIZE
#endif

// -- Pure functions ------------------------------------------------------------
// gnu::pure is not known to MSVC, which warns about it.
#if defined( __GNUC__ ) || defined( __clang__ )
#   define PSI_SWEATER_PURE [[ gnu::pure ]]
#else
#   define PSI_SWEATER_PURE
#endif

// -- Trivial relocation --------------------------------------------------------
// Only Clang knows clang::trivial_abi; GCC warns about the unknown attribute.
#ifdef __clang__
#   define PSI_SWEATER_TRIVIAL_ABI [[ clang::trivial_abi ]]
#else
#   define PSI_SWEATER_TRIVIAL_ABI
#endif

// ── Branch prediction hints ───────────────────────────────────────────────────
#if defined( __GNUC__ ) || defined( __clang__ ) // (MSVC warns about even testing __has_builtin)
#   define PSI_LIKELY(x)   __builtin_expect( !!(x), 1 )
#   define PSI_UNLIKELY(x) __builtin_expect( !!(x), 0 )
#else
#   define PSI_LIKELY(x)   (x)
#   define PSI_UNLIKELY(x) (x)
#endif

// ── Fire-path inlining across translation units ──────────────────────────────
// PSI_SWEATER_LTO_INLINE - on the DEFINITION (in a .cpp) of a small function
// that the fire path calls once per item: hot, and inlined into every caller
// whose translation unit sees the body - its own one always, every other one
// with link-time optimization (see sweater.cmake), where the compiler merges
// the translation units. Without LTO the callers in other translation units
// call the out-of-line definition, as they would without the attribute.
// - Only on the definition, never on a declaration in a header: GCC fails a
//   call that cannot be inlined, "inlining failed in call to 'always_inline'
//   ...: function body not available", in every translation unit that sees
//   the attribute but not the body. Clang (and Clang-CL, which goes through
//   the same branch) takes the attribute from the definition at link time as
//   well.
// - GCC warns "always_inline function might not be inlinable unless also
//   declared inline" (-Wattributes) on the definition: such a definition
//   cannot be `inline` (the out-of-line symbol is what a translation unit
//   without LTO links to), so the .cpp files silence that warning around
//   these definitions (psi/build/disable_warnings.hpp's
//   PSI_WARNING_GCC_OR_CLANG_DISABLE( -Wattributes ) between a push and a pop).
// - MSVC (cl.exe): __forceinline implies inline, so it has no equivalent;
//   nothing.
#if defined( __GNUC__ ) || defined( __clang__ )
#   define PSI_SWEATER_LTO_INLINE BOOST_ATTRIBUTES( BOOST_HOT, always_inline )
#else
#   define PSI_SWEATER_LTO_INLINE
#endif

//------------------------------------------------------------------------------
