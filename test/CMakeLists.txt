cmake_minimum_required( VERSION 3.27.0 )

if ( NOT PROJECT_IS_TOP_LEVEL )
    return()
endif()

if ( CMAKE_CXX_COMPILER_ID MATCHES "Clang" )
    # googletest 1.15 trips clang 21's new -Wcharacter-conversion (promoted to an error
    # by the config_ex -Werror defaults); directory-scoped so it covers the gtest build
    # and the gtest headers included by the tests below.
    add_compile_options( -Wno-character-conversion )
endif()

CPMAddPackage( "gh:google/googletest@1.15.2" )
include( GoogleTest )

# From here on only sweater's own tests are created, so the strict set does not
# apply to googletest itself.
if ( PSI_SWEATER_STRICT_WARNINGS )
    add_compile_options( ${PSI_SWEATER_STRICT_WARNING_FLAGS} )
endif()
if ( WIN32 )
    add_compile_definitions( _CRT_SECURE_NO_WARNINGS ) # the tests read the environment with getenv()
endif()

function( sweater_add_test target_name source )
    add_executable( ${target_name} ${source} )
    target_link_libraries( ${target_name} PRIVATE GTest::gtest_main psi::sweater )
    set_target_properties( ${target_name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test" )
    add_test( NAME ${target_name} COMMAND ${target_name} )
endfunction()

sweater_add_test( sweater_smoke_test        smoke_test.cpp             )
sweater_add_test( sweater_interleave_test   interleave_test.cpp        ) # interleave.hpp: one thread, no pool
sweater_add_test( sweater_queue_memory_test queue_memory_test.cpp      ) # mpmc_moodycamel.hpp: one thread, no pool
sweater_add_test( sweater_shop_stress_test  sweat_shop_stress_test.cpp )
sweater_add_test( sweater_spread_each_test  spread_each_test.cpp       )
sweater_add_test( sweater_schedule_test     schedule_test.cpp          ) # submit_raw(), schedule() and spread_async() on every shop
set_tests_properties( sweater_schedule_test PROPERTIES TIMEOUT 600 ) # a spread that is never resumed hangs the test

# The C++ samples of README.md and docs/, built with the lowest C++ version that the README promises.
sweater_add_test( sweater_documentation_samples_test documentation_samples_test.cpp )
set_target_properties( sweater_documentation_samples_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON )
if ( CMAKE_SYSTEM_NAME STREQUAL "Linux" )
    target_link_libraries( sweater_documentation_samples_test PRIVATE rt ) # shm_open before glibc 2.34
endif()

# Long tasks (long_task.hpp): blocking work started next to the compute work.
# The test replaces the aligned operator new and delete to count the
# allocations of the tasks, and has a main() of its own (it starts copies of
# itself), so each build of it is an executable of its own.
function( sweater_add_long_task_test target_name )
    add_executable( ${target_name} long_task_test.cpp )
    target_link_libraries( ${target_name} PRIVATE GTest::gtest psi::sweater )
    set_target_properties( ${target_name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test" )
    add_test( NAME ${target_name} COMMAND ${target_name} )
    set_tests_properties( ${target_name} PROPERTIES TIMEOUT 600 )
endfunction()

# The implementation the build selects. It also loads a module that starts a
# task, unloads it right after the task ended, and exits processes with such a
# task still running (not on Emscripten, which has no such modules).
sweater_add_long_task_test( sweater_long_task_test )
if ( PSI_SWEATER_IMPL MATCHES "^(generic|single_threaded)$" OR ( NOT PSI_SWEATER_IMPL AND NOT WIN32 AND NOT APPLE ) )
    target_compile_definitions( sweater_long_task_test PRIVATE SWEATER_LONG_TASK_TEST_THREAD_PER_TASK )
endif()
if ( NOT EMSCRIPTEN )
    # The module compiles what of the library it uses (the thread of a task)
    # itself: the static library is not built as position independent code.
    add_library( sweater_long_task_module MODULE long_task_module.cpp )
    if ( NOT WIN32 )
        find_package( Threads REQUIRED )
        target_sources( sweater_long_task_module PRIVATE ../include/psi/sweater/threading/posix/thread.cpp )
        target_link_libraries( sweater_long_task_module PRIVATE Threads::Threads )
    endif()
    target_link_libraries( sweater_long_task_module PRIVATE $<COMPILE_ONLY:psi::sweater> )
    set_target_properties( sweater_long_task_module PROPERTIES LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test" )
    if ( CMAKE_CXX_COMPILER_ID STREQUAL "GNU" )
        # GCC marks the module as one that is never unloaded when it has
        # unique symbols (the statics of inline functions), and the test needs
        # it unloaded.
        target_compile_options( sweater_long_task_module PRIVATE -fno-gnu-unique )
    endif()
    add_dependencies( sweater_long_task_test sweater_long_task_module )
    target_compile_definitions( sweater_long_task_test PRIVATE SWEATER_LONG_TASK_TEST_MODULE="$<TARGET_FILE:sweater_long_task_module>" )
    target_link_libraries( sweater_long_task_test PRIVATE ${CMAKE_DL_LIBS} )
endif()

# These need a shop that runs work without further ado: the libuv one needs a loop
# (sweater_libuv_test and sweater_long_task_libuv_test test it).
if ( PSI_SWEATER_IMPL STREQUAL "libuv" )
    set( sweater_tests_without_a_loop sweater_smoke_test sweater_shop_stress_test sweater_long_task_test )
    set_target_properties( ${sweater_tests_without_a_loop} PROPERTIES EXCLUDE_FROM_ALL ON )
    set_tests_properties ( ${sweater_tests_without_a_loop} PROPERTIES DISABLED         ON )
endif()

# The single_threaded shop (a thread per task), on every platform.
sweater_add_long_task_test( sweater_long_task_single_threaded_test )
target_compile_definitions( sweater_long_task_single_threaded_test PRIVATE SWEATER_LONG_TASK_TEST_SINGLE_THREADED SWEATER_LONG_TASK_TEST_THREAD_PER_TASK )

# Spreads started while the generic pool already has work (from one of its workers, or
# with every worker taken), the lifetime of a spread's state on its caller's stack, and
# the coroutines that the pool resumes.
# Built where the generic pool is the library's implementation.
if ( PSI_SWEATER_IMPL STREQUAL "generic" OR ( NOT PSI_SWEATER_IMPL AND NOT WIN32 AND NOT APPLE ) )
    if ( CMAKE_SYSTEM_NAME STREQUAL "Linux" ) # --wrap lets the test count and refuse the threads of a pool, and refuse memory to its queue
        sweater_add_test( sweater_pool_size_test pool_size_test.cpp )
        target_link_options( sweater_pool_size_test PRIVATE -Wl,--wrap=pthread_create -Wl,--wrap=_ZnwmRKSt9nothrow_t )
    endif()
    sweater_add_test( sweater_nested_spread_test   nested_spread_test.cpp   )
    sweater_add_test( sweater_spread_lifetime_test spread_lifetime_test.cpp )
    sweater_add_test( sweater_coroutine_test       coroutine_test.cpp       )
    if ( CMAKE_SYSTEM_NAME STREQUAL "Linux" ) # --wrap lets the test refuse memory to the pool's queues
        sweater_add_test( sweater_refused_work_test refused_work_test.cpp )
        target_link_options( sweater_refused_work_test PRIVATE -Wl,--wrap=_ZnwmRKSt9nothrow_t )
    endif()
endif()

# Spreads that leave CPUs to others (cpu_sharing.hpp, machine_load.hpp), only built with the options.
if ( PSI_SWEATER_CPU_SHARING )
    sweater_add_test( sweater_cpu_sharing_test cpu_sharing_test.cpp )
    set_tests_properties( sweater_cpu_sharing_test PROPERTIES TIMEOUT 300 )
endif()
if ( PSI_SWEATER_MACHINE_LOAD_LIMIT )
    sweater_add_test( sweater_machine_load_test machine_load_test.cpp )
endif()

# Outcome's coroutine tasks and block_on() on the shop that the build selects
# (not the libuv one, see outcome_tasks.hpp).
if ( PSI_SWEATER_WITH_OUTCOME AND NOT PSI_SWEATER_IMPL STREQUAL "libuv" )
    sweater_add_test( sweater_outcome_tasks_test outcome_tasks_test.cpp )
    set_tests_properties( sweater_outcome_tasks_test PROPERTIES TIMEOUT 600 ) # a task that is never resumed hangs the test
endif()

# TYPED_TEST_SUITE coverage for rw_mutex/futex_rw_mutex and their
# reader/writer-preferring variants (see rw_mutex_contract_test.cpp's header
# comment). mutex_test_traits.hpp is a header-only test helper, not a target.
sweater_add_test( sweater_rw_mutex_contract_test rw_mutex_contract_test.cpp )

# Futex-traffic bounds of the futex_rw_mutex family (a wake per writer sleep, never per
# reader release). futex_rw_mutex.cpp and the platform futex backend are compiled
# straight into this executable with the call-counting hook enabled -- the
# library itself is deliberately not linked, so the hook never reaches it.
if ( WIN32 )
    set( sweater_counted_futex_backend ../include/psi/sweater/threading/windows/futex.cpp )
elseif ( APPLE )
    set( sweater_counted_futex_backend ../include/psi/sweater/threading/apple/futex.cpp )
else()
    set( sweater_counted_futex_backend ../include/psi/sweater/threading/linux/futex.cpp )
endif()
add_executable( sweater_futex_rw_mutex_wake_count_test
    futex_rw_mutex_wake_count_test.cpp
    ../include/psi/sweater/threading/futex_rw_mutex.cpp
    ${sweater_counted_futex_backend}
)
target_compile_definitions( sweater_futex_rw_mutex_wake_count_test PRIVATE PSI_THRD_LITE_FUTEX_RW_MUTEX_COUNTERS )
target_include_directories( sweater_futex_rw_mutex_wake_count_test PRIVATE ../include )
if ( build_SOURCE_DIR ) # psi/build/attributes.hpp (the library target gets this through sweater.cmake)
    target_include_directories( sweater_futex_rw_mutex_wake_count_test PRIVATE "${build_SOURCE_DIR}/include" )
endif()
target_link_libraries( sweater_futex_rw_mutex_wake_count_test PRIVATE GTest::gtest_main Boost::boost )
if ( WIN32 )
    target_link_libraries( sweater_futex_rw_mutex_wake_count_test PRIVATE Synchronization bcrypt )
endif()
set_target_properties( sweater_futex_rw_mutex_wake_count_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test" )
add_test( NAME sweater_futex_rw_mutex_wake_count_test COMMAND sweater_futex_rw_mutex_wake_count_test )

# Low-level psi::thrd_lite::futex tests (bitset wait/wake targeting) -- same backend
# availability as futex_rw_mutex (see rw_mutex_contract_test.cpp for its behavioral
# coverage, folded in above).
sweater_add_test( sweater_futex_test futex_test.cpp )

# The process shared primitives (sharing::process_shared, robust_mutex) used by
# separate processes that map one segment at different addresses. The test starts
# copies of itself as those processes, so it has its own main(). Not on Android
# (no shm_open) or Emscripten (no processes sharing memory).
if ( NOT ANDROID AND NOT EMSCRIPTEN )
    add_executable( sweater_shared_memory_test shared_memory_test.cpp )
    target_link_libraries( sweater_shared_memory_test PRIVATE GTest::gtest psi::sweater )
    if ( CMAKE_SYSTEM_NAME STREQUAL "Linux" )
        target_link_libraries( sweater_shared_memory_test PRIVATE rt ) # shm_open before glibc 2.34
    endif()
    set_target_properties( sweater_shared_memory_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test" )
    add_test( NAME sweater_shared_memory_test COMMAND sweater_shared_memory_test )
    # A lost wake hangs a parent that waits without a timeout: fail it in
    # minutes rather than at ctest's default of 25.
    set_tests_properties( sweater_shared_memory_test PROPERTIES TIMEOUT 300 )
endif()

# psi::thrd_lite::semaphore: a token count that holds many more tokens than threads.
sweater_add_test( sweater_semaphore_test semaphore_test.cpp )

# The same tests with the options that select other code in the semaphores: exact worker
# selection, and the implementation with a condition variable. The sources are compiled
# straight into the executables (the library is deliberately not linked), as for the
# condition variable below.
function( sweater_add_semaphore_test target_name )
    add_executable( ${target_name} semaphore_test.cpp ${sweater_semaphore_sources} )
    # Options, not definitions: they come after CXXFLAGS, which can name another
    # value for the whole build.
    list( TRANSFORM ARGN PREPEND -D OUTPUT_VARIABLE definitions )
    if ( NOT MSVC )
        target_compile_options( ${target_name} PRIVATE -UPSI_SWEATER_EXACT_WORKER_SELECTION )
    endif()
    target_compile_options( ${target_name} PRIVATE ${definitions} )
    target_include_directories( ${target_name} PRIVATE ../include )
    if ( build_SOURCE_DIR )
        target_include_directories( ${target_name} PRIVATE "${build_SOURCE_DIR}/include" )
    endif()
    find_package( Threads REQUIRED )
    target_link_libraries( ${target_name} PRIVATE GTest::gtest_main Boost::boost Threads::Threads )
    if ( WIN32 )
        target_link_libraries( ${target_name} PRIVATE Synchronization bcrypt )
    endif()
    set_target_properties( ${target_name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test" )
    add_test( NAME ${target_name} COMMAND ${target_name} )
endfunction()
set( sweater_semaphore_sources
    ../include/psi/sweater/threading/futex_semaphore.cpp
    ../include/psi/sweater/threading/generic_semaphore.cpp
    ../include/psi/sweater/threading/cpp/spin_lock.cpp
    ${sweater_counted_futex_backend}
)
if ( WIN32 )
    list( APPEND sweater_semaphore_sources ../include/psi/sweater/threading/windows/condvar.cpp )
else()
    list( APPEND sweater_semaphore_sources ../include/psi/sweater/threading/posix/condvar.cpp )
endif()
sweater_add_semaphore_test( sweater_semaphore_exact_selection_test PSI_SWEATER_EXACT_WORKER_SELECTION=true                                     )
sweater_add_semaphore_test( sweater_semaphore_condvar_test         PSI_SWEATER_EXACT_WORKER_SELECTION=true PSI_SWEATER_FORCE_CONDVAR_SEMAPHORE )

# Pool sizing: follows the process's affinity mask (the test re-launches itself restricted).
sweater_add_test( sweater_hardware_concurrency_test hardware_concurrency_test.cpp )

# cgroup CPU quota text parsing (pure functions): hardware_concurrency.cpp is compiled
# straight into the executable with the cgroup support enabled.
if ( CMAKE_SYSTEM_NAME STREQUAL "Linux" )
    add_executable( sweater_cgroup_quota_test cgroup_quota_test.cpp )
    target_include_directories( sweater_cgroup_quota_test PRIVATE ../include )
    if ( build_SOURCE_DIR )
        target_include_directories( sweater_cgroup_quota_test PRIVATE "${build_SOURCE_DIR}/include" )
    endif()
    target_link_libraries( sweater_cgroup_quota_test PRIVATE GTest::gtest_main Boost::boost )
    set_target_properties( sweater_cgroup_quota_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test" )
    add_test( NAME sweater_cgroup_quota_test COMMAND sweater_cgroup_quota_test )
endif()

# Standalone psi::thrd_lite::promise/future pair (future.hpp) -- independent of
# shop::dispatch()/dispatch_lite(), which get their own coverage in
# smoke_test.cpp / sweat_shop_stress_test.cpp.
sweater_add_test( sweater_future_test future_test.cpp )

# psi::thrd_lite::condition_variable timed wait + wait_until() (condvar.hpp).
sweater_add_test( sweater_condvar_test condvar_test.cpp )

# psi::thrd_lite::monitor (monitor.hpp): a mutex and its condition variable as one object.
sweater_add_test( sweater_monitor_test monitor_test.cpp )
if ( CMAKE_SYSTEM_NAME STREQUAL "Linux" ) # --wrap lets the test delay the notification
    target_compile_definitions( sweater_monitor_test PRIVATE SWEATER_TEST_WRAPS_COND_BROADCAST )
    target_link_options( sweater_monitor_test PRIVATE -Wl,--wrap=pthread_cond_broadcast )
endif()

# psi::thrd_lite::thread (thread.hpp).
sweater_add_test( sweater_thread_test thread_test.cpp )
if ( CMAKE_SYSTEM_NAME STREQUAL "Linux" ) # --wrap lets the test refuse threads
    target_compile_definitions( sweater_thread_test PRIVATE SWEATER_TEST_WRAPS_PTHREAD_CREATE )
    target_link_options( sweater_thread_test PRIVATE -Wl,--wrap=pthread_create )
endif()

# The same tests against the condattr (CLOCK_MONOTONIC + pthread_cond_init) fallback
# implementation, which the stock Apple/glibc builds never select (and Apple cannot build). The condvar .cpp is
# compiled straight into the executable (the library is deliberately not linked) so the
# forced define cannot disagree with the library's translation units.
if ( NOT WIN32 AND NOT APPLE ) # (Apple has no pthread_condattr_setclock)
    find_package( Threads REQUIRED )
    add_executable( sweater_condvar_monotonic_attr_test condvar_test.cpp ../include/psi/sweater/threading/posix/condvar.cpp )
    target_compile_definitions( sweater_condvar_monotonic_attr_test PRIVATE PSI_THRD_LITE_CONDVAR_MONOTONIC_ATTR )
    target_include_directories( sweater_condvar_monotonic_attr_test PRIVATE ../include )
    if ( build_SOURCE_DIR )
        target_include_directories( sweater_condvar_monotonic_attr_test PRIVATE "${build_SOURCE_DIR}/include" )
    endif()
    target_link_libraries( sweater_condvar_monotonic_attr_test PRIVATE GTest::gtest_main Boost::boost Threads::Threads )
    set_target_properties( sweater_condvar_monotonic_attr_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test" )
    add_test( NAME sweater_condvar_monotonic_attr_test COMMAND sweater_condvar_monotonic_attr_test )
endif()

# Standalone psi::thrd_lite::outcome_promise/outcome_future pair
# (outcome_future.hpp) -- only built when the Outcome dependency is opted
# into (see sweater.cmake's PSI_SWEATER_WITH_OUTCOME block).
if ( PSI_SWEATER_WITH_OUTCOME )
    sweater_add_test( sweater_outcome_future_test outcome_future_test.cpp )
endif()

# Tests of the libuv implementation — only when libuv headers + library are
# available.
find_path( SWEATER_LIBUV_INCLUDE_DIR NAMES uv.h )
find_library( SWEATER_LIBUV_LIBRARY NAMES uv libuv )

if ( SWEATER_LIBUV_INCLUDE_DIR AND SWEATER_LIBUV_LIBRARY )
    message( STATUS "sweater: libuv found — building sweater_libuv_test (${SWEATER_LIBUV_LIBRARY})" )

    add_executable( sweater_libuv_test libuv_test.cpp )
    target_include_directories( sweater_libuv_test PRIVATE "${SWEATER_LIBUV_INCLUDE_DIR}" )
    target_link_libraries( sweater_libuv_test PRIVATE GTest::gtest_main psi::sweater "${SWEATER_LIBUV_LIBRARY}" )
    set_target_properties( sweater_libuv_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test" )
    add_test( NAME sweater_libuv_test COMMAND sweater_libuv_test )
    # libuv reads the size of its pool once per process.
    foreach( size 0 7 )
        add_test( NAME sweater_libuv_pool_size_${size}_test COMMAND sweater_libuv_test --gtest_filter=SweaterLibuv.NumberOfWorkers* )
        set_tests_properties( sweater_libuv_pool_size_${size}_test PROPERTIES ENVIRONMENT UV_THREADPOOL_SIZE=${size} )
    endforeach()

    # Long tasks of the libuv shop (a thread per task).
    sweater_add_long_task_test( sweater_long_task_libuv_test )
    target_compile_definitions( sweater_long_task_libuv_test PRIVATE SWEATER_LONG_TASK_TEST_LIBUV SWEATER_LONG_TASK_TEST_THREAD_PER_TASK )
    target_include_directories( sweater_long_task_libuv_test PRIVATE "${SWEATER_LIBUV_INCLUDE_DIR}" )
    target_link_libraries( sweater_long_task_libuv_test PRIVATE "${SWEATER_LIBUV_LIBRARY}" )
else()
    message( STATUS "sweater: libuv not found — skipping sweater_libuv_test" )
endif()

# Shop overhead microbenchmark, every implementation (not a ctest — run
# manually): generic always; the system's pool where one exists (Windows TP /
# Apple GCD); libuv when available. On Windows/Apple the library excludes
# generic.cpp (native impls are the platform default) — compile it into the
# bench directly.
add_executable( sweater_shop_bench EXCLUDE_FROM_ALL shop_overhead_bench.cpp )
target_link_libraries( sweater_shop_bench PRIVATE psi::sweater )
set_target_properties( sweater_shop_bench PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test" )
if ( ( WIN32 OR APPLE ) AND NOT ( PSI_SWEATER_IMPL STREQUAL "generic" ) ) # a native default leaves generic.cpp out of the library; the bench compares against it
    target_sources( sweater_shop_bench PRIVATE ../include/psi/sweater/impls/generic.cpp )
endif()
if ( SWEATER_LIBUV_INCLUDE_DIR AND SWEATER_LIBUV_LIBRARY )
    target_compile_definitions( sweater_shop_bench PRIVATE SWEATER_BENCH_HAS_LIBUV )
    target_include_directories( sweater_shop_bench PRIVATE "${SWEATER_LIBUV_INCLUDE_DIR}" )
    target_link_libraries     ( sweater_shop_bench PRIVATE "${SWEATER_LIBUV_LIBRARY}" )
endif()

# The generic pool against the platform's own one, with the same scenarios
# (not a ctest - run manually, see the header of platform_bench.cpp).
add_executable( sweater_platform_bench EXCLUDE_FROM_ALL platform_bench.cpp )
target_link_libraries( sweater_platform_bench PRIVATE psi::sweater )
set_target_properties( sweater_platform_bench PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test" )
if ( ( WIN32 OR APPLE ) AND NOT ( PSI_SWEATER_IMPL STREQUAL "generic" ) )
    target_sources( sweater_platform_bench PRIVATE ../include/psi/sweater/impls/generic.cpp )
endif()

# Interleaved binary searches against the plain loops, from the L1 cache to
# past the last level cache (not a ctest - run manually, see the header of
# interleave_bench.cpp).
add_executable( sweater_interleave_bench EXCLUDE_FROM_ALL interleave_bench.cpp )
target_link_libraries( sweater_interleave_bench PRIVATE psi::sweater )
set_target_properties( sweater_interleave_bench PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test" )

# Module correctness smoke test (module.cmake, PSI_SWEATER_MODULE) — only built when the option
# is on, so it adds nothing to the default (off) CI matrix.
if ( PSI_SWEATER_MODULE AND TARGET psi_sweater_module )
    add_executable( sweater_module_smoke_test module_smoke_test.cpp )
    # psi_sweater_module supplies the declarations (import psi.sweater;); psi::sweater supplies
    # the real out-of-line definitions those declarations point at (the thread-pool worker loop,
    # the futex/semaphore/barrier backends, ...).
    target_link_libraries( sweater_module_smoke_test PRIVATE psi::sweater_module psi::sweater )
    set_target_properties( sweater_module_smoke_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test"
        CXX_SCAN_FOR_MODULES ON
        DISABLE_PRECOMPILE_HEADERS ON
    )
    add_test( NAME sweater_module_smoke_test COMMAND sweater_module_smoke_test )
endif()

# spread_the_sweat benchmark harness (not a ctest - run manually, see the header
# of spread_bench.cpp). Built from the same sources on every revision being
# compared (the file and this block are copied onto the revision's tree), so
# what the library offers is detected here rather than assumed:
# SWEATER_BENCH_SPREAD_MECHANISM only labels the output.
add_executable( sweater_spread_bench EXCLUDE_FROM_ALL spread_bench.cpp )
target_link_libraries( sweater_spread_bench PRIVATE psi::sweater )
set_target_properties( sweater_spread_bench PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test" )
if ( ( WIN32 OR APPLE ) AND NOT ( PSI_SWEATER_IMPL STREQUAL "generic" ) ) # the library leaves generic.cpp out where the system's pool is the default
    target_sources( sweater_spread_bench PRIVATE ../include/psi/sweater/impls/generic.cpp )
endif()
file( READ "${CMAKE_CURRENT_SOURCE_DIR}/../include/psi/sweater/impls/generic.hpp" sweater_bench_generic_hpp )
if ( sweater_bench_generic_hpp MATCHES "invite_(helpers|workers)" )
    set( sweater_bench_mechanism 7 ) # 6, and a nested spread leaves the sleepers to the enclosing spread
elseif ( sweater_bench_generic_hpp MATCHES "queue_ticket" )
    set( sweater_bench_mechanism 6 ) # state on the caller's stack, one ticket per slot, invites for idle workers
elseif ( sweater_bench_generic_hpp MATCHES "spread_publications_" )
    set( sweater_bench_mechanism 5 ) # workers look for spreads on a board of the active ones
elseif ( sweater_bench_generic_hpp MATCHES "struct entry_slot" )
    set( sweater_bench_mechanism 4 ) # one queue entry per spread, put back while it can use workers
elseif ( sweater_bench_generic_hpp MATCHES "struct spread_slot" )
    set( sweater_bench_mechanism 3 ) # state on the caller's stack, invites naming its slot
elseif ( sweater_bench_generic_hpp MATCHES "struct shared_spread" AND NOT sweater_bench_generic_hpp MATCHES "dispatch_workers" )
    set( sweater_bench_mechanism 2 ) # every spread shares its iterations
elseif ( sweater_bench_generic_hpp MATCHES "struct shared_spread" )
    set( sweater_bench_mechanism 1 ) # only a spread from a busy pool does
else()
    set( sweater_bench_mechanism 0 )
endif()
find_package( Git QUIET )
set( sweater_bench_revision "unknown" )
if ( GIT_FOUND )
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short=12 HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE sweater_bench_revision OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
    )
    execute_process( # the library itself, not this harness, which is copied onto other revisions
        COMMAND "${GIT_EXECUTABLE}" status --porcelain -- ../include
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE sweater_bench_library_changes OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
    )
    if ( sweater_bench_library_changes )
        string( APPEND sweater_bench_revision "-dirty" )
    endif()
endif()
file( READ "${CMAKE_CURRENT_SOURCE_DIR}/../include/psi/sweater/threading/semaphore.hpp" sweater_bench_semaphore_hpp )
if ( sweater_bench_semaphore_hpp MATCHES "semaphore_stats_so_far" )
    target_compile_definitions( sweater_spread_bench PRIVATE SWEATER_BENCH_SEMAPHORE_STATS )
endif()
target_compile_definitions( sweater_spread_bench PRIVATE
    SWEATER_BENCH_SPREAD_MECHANISM=${sweater_bench_mechanism}
    SWEATER_BENCH_REVISION="${sweater_bench_revision}"
)
