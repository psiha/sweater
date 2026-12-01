////////////////////////////////////////////////////////////////////////////////
///
/// \file process_exit.hpp
/// ----------------------
///
/// Whether the process is exiting and its other threads are already gone,
/// which a wait for one of those threads has to know about, or it would wait
/// for ever.
///
/// On Windows, ExitProcess ends every thread but the calling one first, and
/// only then tells the DLLs that the process detaches, which is when the
/// static destructors of a DLL run. A static destructor that waits for a
/// thread to do something would hang there. On Linux and macOS, exit() runs
/// the static destructors (of the executable and of the shared libraries)
/// while the other threads still run, so there is nothing to detect.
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
#ifdef _WIN32
#   ifndef WIN32_LEAN_AND_MEAN
#       define WIN32_LEAN_AND_MEAN
#   endif
#   include <windows.h>

#   include <bit>
#endif
//------------------------------------------------------------------------------
namespace psi::sweater::detail
{
//------------------------------------------------------------------------------

/// Whether the process is exiting and has already ended its other threads.
#ifdef _WIN32
inline bool other_threads_ended_by_process_exit() noexcept
{
    // ntdll's RtlDllShutdownInProgress() is what the loader itself uses to
    // tell DLLs that the process detaches; the SDK does not declare it.
    using shutdown_in_progress_function = BOOLEAN ( NTAPI * )();
    static auto const shutdown_in_progress{ std::bit_cast<shutdown_in_progress_function>( ::GetProcAddress( ::GetModuleHandleW( L"ntdll.dll" ), "RtlDllShutdownInProgress" ) ) };
    return shutdown_in_progress && shutdown_in_progress();
}
#else
constexpr bool other_threads_ended_by_process_exit() noexcept { return false; }
#endif

//------------------------------------------------------------------------------
} // namespace psi::sweater::detail
//------------------------------------------------------------------------------
