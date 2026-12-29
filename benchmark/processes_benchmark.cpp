//==============================================================================
// What parallel loops cost when several processes run them at once, each with a
// pool of its own: without a limit, and with those that this build has
// (PSI_SWEATER_CPU_SHARING, PSI_SWEATER_MACHINE_LOAD_LIMIT). See
// docs/benchmarks.md.
//
//   sweater_processes_benchmark [ milliseconds [ rounds [ microseconds between loops ] ] ]
//
// Every process runs the same loop again and again for the given time: one of
// many short iterations, and one with the same work in a few long ones, where
// all threads wait for the last. An iteration is a fixed amount of
// computation, so a loop that has to share its CPUs takes longer. The limits
// take turns within a round, and every run has new processes.
//==============================================================================

#include <psi/sweater/impls/generic.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
//------------------------------------------------------------------------------
namespace
{
//------------------------------------------------------------------------------

using shop         = psi::sweater::generic::shop;
using clock_type   = std::chrono::steady_clock;
using microseconds = std::chrono::duration<double, std::micro>;

enum struct limit { none, cpu_sharing, machine_load };

constexpr limit limits[]
{
    limit::none,
#if PSI_SWEATER_CPU_SHARING
    limit::cpu_sharing,
#endif
#if PSI_SWEATER_MACHINE_LOAD_LIMIT
    limit::machine_load,
#endif
};
constexpr char const * names[]{ "no limit", "cpu sharing", "machine load" };

constexpr std::uint32_t most_processes{ 8 };

struct shape
{
    std::uint32_t iterations;
    std::uint32_t steps; // of an iteration: a thousand take about 1 to 2 us
};
constexpr shape shapes[]{ { 256, 5000 }, { 16, 80000 } };

struct result
{
    double loops_per_second{ 0 }; // of all processes together
    double cpu_per_loop    { 0 }; // microseconds of CPU time
    double slow_loop       { 0 }; // microseconds: one loop in a hundred takes longer (the mean of the processes)
};

struct shared_state
{
#if PSI_SWEATER_CPU_SHARING
    psi::sweater::cpu_sharing::shared_word word;
#endif
    std::atomic<std::uint32_t> ready;
    std::atomic<bool>          start;
    result                     results[ most_processes ];
};

std::uint64_t iteration( std::uint64_t value, std::uint32_t const steps ) noexcept
{
    for ( std::uint32_t step{ 0 }; step < steps; ++step )
        value = ( value ^ ( value >> 29 ) ) * 0xBF58'476D'1CE4'E5B9 + step;
    return value;
}

double cpu_time() noexcept
{
    ::rusage usage;
    ::getrusage( RUSAGE_SELF, &usage );
    return 1e6 * static_cast<double>( usage.ru_utime.tv_sec + usage.ru_stime.tv_sec ) + static_cast<double>( usage.ru_utime.tv_usec + usage.ru_stime.tv_usec );
}

void run_process( shared_state & state, ::pid_t const parent, std::uint32_t const index, limit const limit, shape const shape, std::chrono::milliseconds const duration, std::chrono::microseconds const pause )
{
    shop pool;
#if PSI_SWEATER_CPU_SHARING
    psi::sweater::cpu_sharing const sharing{ state.word, pool.number_of_workers() };
    if ( limit == limit::cpu_sharing )
        pool.share_cpus( &sharing );
#endif
#if PSI_SWEATER_MACHINE_LOAD_LIMIT
    if ( ( limit == limit::machine_load ) && !pool.limit_by_machine_load() )
        std::_Exit( EXIT_FAILURE );
#endif
    std::atomic<std::uint64_t> sink{ 0 };
    auto const loop
    {
        [ & ]
        {
            pool.spread_the_sweat( shape.iterations, [ & ]( std::uint32_t const begin, std::uint32_t const end ) noexcept
            {
                std::uint64_t sum{ 0 };
                for ( auto i{ begin }; i != end; ++i )
                    sum += iteration( i, shape.steps );
                sink.fetch_add( sum, std::memory_order_relaxed );
            } );
        }
    };
    loop();
    ++state.ready;
    while ( !state.start )
    {
        if ( ::getppid() != parent )
            std::_Exit( EXIT_FAILURE ); // the parent was killed: nobody starts the run any more
        std::this_thread::yield();
    }

    std::vector<double> times;
    auto const cpu_before{ cpu_time()        };
    auto const begin     { clock_type::now() };
    auto       now       { begin             };
    while ( now - begin < duration )
    {
        auto const loop_begin{ clock_type::now() };
        loop();
        now = clock_type::now();
        times.push_back( microseconds{ now - loop_begin }.count() );
        if ( pause.count() )
        {
            std::this_thread::sleep_for( pause );
            now = clock_type::now();
        }
    }
    auto const loops{ static_cast<double>( times.size() ) };
    auto const slow { times.begin() + static_cast<std::ptrdiff_t>( times.size() * 99 / 100 ) };
    std::ranges::nth_element( times, slow );
    state.results[ index ] = { loops / ( microseconds{ now - begin }.count() / 1e6 ), ( cpu_time() - cpu_before ) / loops, *slow };
}

result run( std::uint32_t const processes, limit const limit, shape const shape, std::chrono::milliseconds const duration, std::chrono::microseconds const pause )
{
    auto const p_memory{ ::mmap( nullptr, sizeof( shared_state ), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0 ) };
    if ( p_memory == MAP_FAILED )
        std::exit( EXIT_FAILURE );
    auto &     state { *static_cast<shared_state *>( p_memory ) };
    auto const parent{ ::getpid() };
    for ( std::uint32_t index{ 0 }; index < processes; ++index )
    {
        auto const child{ ::fork() };
        if ( child < 0 )
            std::exit( EXIT_FAILURE );
        if ( child == 0 )
        {
            run_process( state, parent, index, limit, shape, duration, pause );
            std::_Exit( EXIT_SUCCESS );
        }
    }
    while ( ( state.ready < processes ) && ( ::waitpid( -1, nullptr, WNOHANG ) == 0 ) ) // none has failed
        std::this_thread::sleep_for( std::chrono::milliseconds{ 1 } );
    state.start = true;
    result all;
    int    status;
    while ( ::wait( &status ) > 0 )
        if ( status )
            std::exit( EXIT_FAILURE );
    for ( std::uint32_t index{ 0 }; index < processes; ++index )
    {
        auto const & one{ state.results[ index ] };
        if ( !( one.loops_per_second > 0 ) )
            std::exit( EXIT_FAILURE );
        all.loops_per_second += one.loops_per_second;
        all.cpu_per_loop     += one.cpu_per_loop / processes;
        all.slow_loop        += one.slow_loop    / processes;
    }
    ::munmap( p_memory, sizeof( shared_state ) );
    return all;
}

double median( std::vector<result> const & runs, double result::* const field )
{
    std::vector<double> values;
    for ( auto const & one : runs )
        values.push_back( one.*field );
    std::ranges::sort( values );
    return values[ values.size() / 2 ];
}

void print_load()
{
    char text[ 64 ]{};
    if ( auto const file{ std::fopen( "/proc/loadavg", "r" ) } )
    {
        if ( std::fgets( text, sizeof( text ), file ) )
            std::printf( "load before the first run: %s", text );
        std::fclose( file );
    }
}

//------------------------------------------------------------------------------
} // anonymous namespace
//------------------------------------------------------------------------------

int main( int const argc, char const * const argv[] )
{
    auto const number  { [ & ]( int const index, int const otherwise ) { return ( argc > index ) ? std::atoi( argv[ index ] ) : otherwise; } };
    auto const duration{ std::chrono::milliseconds{ number( 1, 1000 ) } };
    auto const rounds  { number( 2, 5 ) };
    auto const pause   { std::chrono::microseconds{ number( 3, 0 ) } };
    if ( ( duration.count() <= 0 ) || ( rounds <= 0 ) || ( pause.count() < 0 ) )
    {
        std::fputs( "sweater_processes_benchmark [ milliseconds [ rounds [ microseconds between loops ] ] ]\n", stderr );
        return EXIT_FAILURE;
    }
    std::setvbuf( stdout, nullptr, _IONBF, 0 ); // the new processes must not write it again
    print_load();
    std::printf( "%u CPUs, median of %d runs of %d ms\n\n", std::thread::hardware_concurrency(), rounds, static_cast<int>( duration.count() ) );
    for ( auto const & shape : shapes )
    {
        std::printf( "a loop of %u iterations of %u steps\n", shape.iterations, shape.steps );
        std::printf( "%-10s %-13s %14s %18s %22s\n", "processes", "limit", "loops/s, all", "CPU per loop [us]", "1 loop in 100 [us] >" );
        for ( std::uint32_t processes{ 1 }; processes <= most_processes; processes *= 2 )
        {
            std::vector<result> results[ std::size( limits ) ];
            for ( auto round{ 0 }; round < rounds; ++round )
                for ( std::size_t variant{ 0 }; variant < std::size( limits ); ++variant )
                    results[ variant ].push_back( run( processes, limits[ variant ], shape, duration, pause ) );
            for ( std::size_t variant{ 0 }; variant < std::size( limits ); ++variant )
                std::printf( "%-10u %-13s %14.0f %18.0f %22.0f\n", processes, names[ static_cast<int>( limits[ variant ] ) ], median( results[ variant ], &result::loops_per_second ), median( results[ variant ], &result::cpu_per_loop ), median( results[ variant ], &result::slow_loop ) );
        }
        std::puts( "" );
    }
}
