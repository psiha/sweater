# The benchmark suite (see the header of sweater_benchmarks.cpp and docs/benchmarks.md).
# Built only with -DSWEATER_BENCHMARKS=ON. It measures the implementation the build
# selects (PSI_SWEATER_IMPL, or the platform's default).
add_executable( sweater_benchmarks sweater_benchmarks.cpp )
target_link_libraries( sweater_benchmarks PRIVATE psi::sweater )
set_target_properties( sweater_benchmarks PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/benchmark" )

# A tiny run that checks every case computes the right answer (no timing is asserted).
add_test( NAME sweater_benchmarks_smoke COMMAND sweater_benchmarks --size smoke )
set_tests_properties( sweater_benchmarks_smoke PROPERTIES TIMEOUT 300 )

# A count that is not a plain non-negative number is refused ("needs a number"), not read as a huge one.
add_test( NAME sweater_benchmarks_rejects_negative_count COMMAND sweater_benchmarks --runs=-1 )
set_tests_properties( sweater_benchmarks_rejects_negative_count PROPERTIES PASS_REGULAR_EXPRESSION "--runs needs a number" )

# Several processes that run parallel loops at once, with the limits that the build has.
if ( UNIX AND ( PSI_SWEATER_CPU_SHARING OR PSI_SWEATER_MACHINE_LOAD_LIMIT ) )
    add_executable( sweater_processes_benchmark processes_benchmark.cpp )
    target_link_libraries( sweater_processes_benchmark PRIVATE psi::sweater )
    set_target_properties( sweater_processes_benchmark PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/benchmark" )
    add_test( NAME sweater_processes_benchmark_smoke COMMAND sweater_processes_benchmark 5 1 )
    set_tests_properties( sweater_processes_benchmark_smoke PROPERTIES TIMEOUT 300 )
endif()
