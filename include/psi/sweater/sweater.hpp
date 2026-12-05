////////////////////////////////////////////////////////////////////////////////
///
/// \file sweater.hpp
/// -----------------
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
#include "threading/hardware_concurrency.hpp"

#include <chrono>

#include "dispatch_tracking.hpp"

#  if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY == 1
#   define PSI_SWEATER_IMPL single_threaded
#	include "impls/single_threaded.hpp"
#elif defined( PSI_SWEATER_USE_LIBUV ) && !defined( PSI_SWEATER_IMPL )
#   define PSI_SWEATER_IMPL libuv
#	include "impls/libuv.hpp"
#elif defined( __APPLE__ ) && !defined( PSI_SWEATER_IMPL )
#   define PSI_SWEATER_IMPL apple
#	include "impls/apple.hpp"
#elif defined( _WIN32 ) && !defined( PSI_SWEATER_IMPL )
#   define PSI_SWEATER_IMPL windows
#	include "impls/windows.hpp"
#elif defined( PSI_SWEATER_IMPL )
#include <boost/preprocessor/stringize.hpp>
#	include BOOST_PP_STRINGIZE( impls/PSI_SWEATER_IMPL.hpp )
#else
#   undef  PSI_SWEATER_IMPL
#   define PSI_SWEATER_IMPL generic
#	include "impls/generic.hpp"
#endif

// Detect linker-level ODR mismatches between TUs compiled with different impls.
// Skipped on clang-cl: macro-stringize does not expand to a string literal
// inside #pragma detect_mismatch arguments there.
#if defined( _MSC_VER ) && !defined( __clang__ )
#   include <boost/preprocessor/stringize.hpp>
    // __pragma, unlike #pragma, expands the macros in its operand.
#   define PSI_SWEATER_DETECT_IMPL_MISMATCH( impl ) __pragma( detect_mismatch( "psi::sweater implementation", BOOST_PP_STRINGIZE( impl ) ) )
    PSI_SWEATER_DETECT_IMPL_MISMATCH( PSI_SWEATER_IMPL )
#   undef  PSI_SWEATER_DETECT_IMPL_MISMATCH
#endif // MSVC (not clang-cl)

//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

using namespace PSI_SWEATER_IMPL;

[[ nodiscard ]] inline std::size_t in_flight_count() noexcept
{
    return detail::in_flight_count();
}

[[ nodiscard ]] inline bool wait_until_idle(
    std::chrono::steady_clock::duration timeout = std::chrono::minutes{ 5 }
) noexcept
{
    return detail::wait_until_idle( timeout );
}

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
