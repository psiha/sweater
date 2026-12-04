////////////////////////////////////////////////////////////////////////////////
/// A module (a DLL or a shared library) for long_task_test.cpp, which loads it,
/// lets it start a long task held in one of its statics, and then either ends
/// the task and unloads the module at once, or exits the process with the
/// task still running, so that the static's destructor ends it during the
/// exit. Built with the library's own implementation.
////////////////////////////////////////////////////////////////////////////////
#include <psi/sweater/sweater.hpp>

#include <atomic>
#include <stop_token>
#include <utility>

#ifdef _WIN32
#   define SWEATER_TEST_MODULE_EXPORT extern "C" __declspec( dllexport )
#else
#   define SWEATER_TEST_MODULE_EXPORT extern "C" __attribute__(( visibility( "default" ) ))
#endif
//------------------------------------------------------------------------------

namespace
{
    std::atomic<bool> started{ false };

    // Destroyed when the module is unloaded, or during the exit of the process.
    psi::sweater::long_task task;
} // anonymous namespace

/// Starts a task that blocks until it is asked to stop, and returns once it
/// runs (false when it could not be started).
SWEATER_TEST_MODULE_EXPORT bool sweater_long_task_module_start() noexcept
{
    started.store( false );
    auto result{ psi::sweater::shop::start_long_task( []( std::stop_token const token ) noexcept
    {
        std::atomic<bool> stop{ false };
        std::stop_callback const wake{ token, [ &stop ]() noexcept { stop.store( true ); stop.notify_all(); } };
        started.store( true );
        started.notify_all();
        stop.wait( false );
    } ) };
    if ( !std::move( result ) )
        return false;
    task = *std::move( result );
    started.wait( false );
    return true;
}

/// Ends the task: when this returns, the module may be unloaded.
SWEATER_TEST_MODULE_EXPORT void sweater_long_task_module_stop() noexcept
{
    task.request_stop();
    task.wait();
}
