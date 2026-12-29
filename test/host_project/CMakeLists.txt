# A project that uses sweater: with its own concurrentqueue target and without a
# C++ version. Configure and build this directory by itself.
cmake_minimum_required( VERSION 3.27.0 )

project( sweater_host_project CXX )

include( FetchContent )
FetchContent_Declare( host_concurrentqueue
    GIT_REPOSITORY https://github.com/cameron314/concurrentqueue.git
    GIT_TAG        f8ea55c7e889fe9ba009eee166283ea24a531001
    SOURCE_DIR     ${CMAKE_BINARY_DIR}/host_queue/concurrentqueue
    SOURCE_SUBDIR  only_the_headers # a directory that does not exist: nothing of it is added to the build
)
FetchContent_MakeAvailable( host_concurrentqueue )
add_library( concurrentqueue INTERFACE )
target_include_directories( concurrentqueue INTERFACE ${CMAKE_BINARY_DIR}/host_queue )

add_subdirectory( ../.. sweater )

add_executable( sweater_host main.cpp )
target_link_libraries( sweater_host PRIVATE psi::sweater )

enable_testing()
add_test( NAME sweater_host COMMAND sweater_host )
