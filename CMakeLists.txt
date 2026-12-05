cmake_minimum_required( VERSION 3.27.0 )

project( sweater CXX )

###################
## Deps
###################

# Download CPM.cmake

file(
  DOWNLOAD
  https://github.com/cpm-cmake/CPM.cmake/releases/latest/download/get_cpm.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/cmake/get_cpm.cmake
)
set( CPM_SOURCE_CACHE "${CMAKE_CURRENT_BINARY_DIR}/deps" )

if ( APPLE ) # :wat: GH CI
    set( GIT_EXECUTABLE /usr/bin/git CACHE FILEPATH "Path to git executable" FORCE )
endif()

include( ${CMAKE_CURRENT_BINARY_DIR}/cmake/get_cpm.cmake )


# Boost (header-only consumers: config, assert, container, core, preprocessor
# and their transitive dependencies).

set( boost_ver boost-1.90.0 )
CPMAddPackage( "gh:boostorg/static_assert#${boost_ver}"   ) # Boost::core dependency
CPMAddPackage( "gh:boostorg/throw_exception#${boost_ver}" ) # Boost::core dependency
CPMAddPackage( "gh:boostorg/config#${boost_ver}"          )
CPMAddPackage( "gh:boostorg/intrusive#${boost_ver}"       ) # Boost::container dependency
CPMAddPackage( "gh:boostorg/move#${boost_ver}"            ) # Boost::container dependency
CPMAddPackage( "gh:boostorg/type_traits#${boost_ver}"     )
CPMAddPackage( "gh:boostorg/assert#${boost_ver}"          )
CPMAddPackage( "gh:boostorg/container#${boost_ver}"       )
CPMAddPackage( "gh:boostorg/core#${boost_ver}"            )
CPMAddPackage( "gh:boostorg/preprocessor#${boost_ver}"    )
CPMAddPackage( "gh:boostorg/predef#${boost_ver}"          ) # Boost::winapi dependency
CPMAddPackage( "gh:boostorg/winapi#${boost_ver}"          ) # psi::err's last_win32_error (the error of a failed long task start)

# Unofficial psiha Boost bits.
# Fetched explicitly (not just left to functionoid's transitive pull) and
# BEFORE functionoid below so PSI_COLD's include dir gets wired regardless
# of functionoid's own dependency graph - CPM dedupes by package name on
# first-request-wins, so whichever request comes first controls the source.
CPMAddPackage( "gh:psiha/build#master" ) # PSI_COLD
# config_ex and err are pinned to commits with the ARM64EC calling-convention fix (config_ex), and the
# opt-in Debug check that kept dylibs from unloading, std::system_error exceptions and warning-free headers (err). Move both back to #master once merged.
CPMAddPackage( "gh:psiha/config_ex#bf2cc54d50838ff98a64f05104a6505f6a0ecd3b"   ) # BOOST_ASSUME / BOOST_NOINLINE / ...
CPMAddPackage( "gh:psiha/err#785f3610f800de6d8ee953dc5ea4c5a840d821fc"       ) # fallible_result (start_long_task)
CPMAddPackage( "gh:psiha/functionoid#29ce9b4a4140acd0507c77e8c9c8f9bb8220e5e8" ) # generic-impl work_t backend (sweater.cmake picks up functionoid_SOURCE_DIR)

# An aggregate Boost::boost INTERFACE target so sweater.cmake's `if ( TARGET
# Boost::boost )` linkage resolves the same way it does inside the rama host.
if ( NOT TARGET Boost::boost )
    add_library( Boost::boost INTERFACE IMPORTED )
    target_link_libraries( Boost::boost INTERFACE
        Boost::config Boost::assert Boost::container Boost::core Boost::preprocessor Boost::winapi
    )
    target_include_directories( Boost::boost INTERFACE "${config_ex_SOURCE_DIR}/include" )
endif()


###################
## Toolchain
###################

set( CMAKE_CXX_STANDARD 26 )
add_compile_definitions( BOOST_ALL_NO_LIB )
if ( WIN32 )
    add_compile_definitions( WIN32_LEAN_AND_MEAN NOMINMAX )
endif()


###################
## Target
###################

include( ${CMAKE_CURRENT_LIST_DIR}/sweater.cmake )
include( ${CMAKE_CURRENT_LIST_DIR}/module.cmake )


###################
## Testing (standalone)
###################

if ( PROJECT_IS_TOP_LEVEL )
    enable_testing()
    add_subdirectory( test )
endif()

###################
## Benchmarks (opt-in)
###################

option( SWEATER_BENCHMARKS "Build the benchmark suite (benchmark/, docs/benchmarks.md)" OFF )
if ( SWEATER_BENCHMARKS )
    enable_testing() # for the smoke test (a repeated call is harmless)
    add_subdirectory( benchmark )
endif()
