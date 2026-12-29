cmake_minimum_required( VERSION 3.27.0 )

project( sweater CXX )

###################
## Deps
###################

# Every dependency is pinned, so that an old version still builds.

# Download CPM.cmake

file(
  DOWNLOAD
  https://github.com/cpm-cmake/CPM.cmake/releases/download/v0.43.2/get_cpm.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/cmake/get_cpm.cmake
  EXPECTED_HASH SHA256=ffeb85103e3b9567dd2b2d815176cf5bfb9d1de8affb7033d848a0899247ca46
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
if ( CMAKE_SIZEOF_VOID_P EQUAL 4 )
    CPMAddPackage( "gh:boostorg/align#${boost_ver}"       ) # the queue's allocations on 32 bit targets (mpmc_moodycamel.hpp)
endif()

# Unofficial psiha Boost bits.
# Fetched explicitly (not just left to functionoid's transitive pull) and
# BEFORE functionoid (which sweater.cmake fetches) so PSI_COLD's include dir
# gets wired regardless of functionoid's own dependency graph - CPM dedupes by
# package name on first-request-wins, so whichever request comes first controls
# the source.
CPMAddPackage( "gh:psiha/build#1fb9a946dd88c6ab1bdcdd1daeb5ecb103442a85"     ) # PSI_COLD
CPMAddPackage( "gh:psiha/config_ex#f7211b7ef9098714cd39bc983d61891421d143c8" ) # BOOST_ASSUME / BOOST_NOINLINE / ...
CPMAddPackage( "gh:psiha/err#b0755d7178bcf9013f0eac01762885176a4f3be5"       ) # fallible_result (start_long_task)

# An aggregate Boost::boost INTERFACE target so sweater.cmake's `if ( TARGET
# Boost::boost )` linkage resolves the same way it does in a program with its own Boost::boost.
if ( NOT TARGET Boost::boost )
    add_library( Boost::boost INTERFACE IMPORTED )
    target_link_libraries( Boost::boost INTERFACE
        Boost::config Boost::assert Boost::container Boost::core Boost::preprocessor Boost::winapi
        $<TARGET_NAME_IF_EXISTS:Boost::align>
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
