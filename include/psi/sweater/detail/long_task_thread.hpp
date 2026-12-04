////////////////////////////////////////////////////////////////////////////////
///
/// \file long_task_thread.hpp
/// --------------------------
///
/// How the implementations without a pool for blocking work (generic, libuv,
/// single_threaded) run a long task: on a thread of its own, started for the
/// task and joined by its handle (see long_task.hpp).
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
#include "../long_task.hpp"
#include "../threading/thread.hpp"
#include "process_exit.hpp"
//------------------------------------------------------------------------------
namespace psi::sweater::detail
{
//------------------------------------------------------------------------------

/// The runner of a long task (see long_task_block) that starts a thread for
/// the task. The handle joins the thread: the join returns only once the
/// thread has exited, so no code of the module that started the task runs on
/// it any more, and the module may be unloaded right after.
class long_task_thread
{
public:
    [[ nodiscard ]] os_error start( long_task_state & state ) noexcept
    {
        return os_error{ static_cast<os_error::value_type>( thread_.start_with_error( [ p_state = &state ]() noexcept { p_state->run(); } ) ) };
    }

    [[ nodiscard ]] bool join() noexcept
    {
        // The thread was ended with the others by the exit (Windows), maybe
        // in the middle of the work: the handle leaves the task to the exit.
        if ( PSI_UNLIKELY( other_threads_ended_by_process_exit() ) )
            return false;
        thread_.join();
        return true;
    }

private:
    thrd_lite::thread thread_;
}; // class long_task_thread

//------------------------------------------------------------------------------
} // namespace psi::sweater::detail
//------------------------------------------------------------------------------
