////////////////////////////////////////////////////////////////////////////////
/// interleave() benchmark: binary searches over a sorted array of 32 bit keys,
/// on one thread, from the size of the L1 cache to past the last level cache.
///
/// Methods (ns per lookup, the best of --reps runs of --lookups random keys):
///   branchy      std::lower_bound
///   branchless   the same search with a select instead of a branch
///   seq best     the faster of the two: every gain is reported against it,
///                because which of the two is faster depends on the processor
///   il<G>        interleave<G>(): G searches in flight, a prefetch and a
///                switch before each probe
///   il<16> off   interleave<16>( ..., enabled = false ): the same bodies one
///                after another, which is the cost of the coroutines alone
///
/// Usage: build/test/sweater_interleave_bench [--max-mb=M] [--lookups=N] [--reps=R]
/// One row per array size: size, then each method's ns per lookup, then the
/// gain of the best il<G> over seq best. Pin the process to one core and run
/// it on a quiet machine; report the machine, the compiler and the flags with
/// every number.
////////////////////////////////////////////////////////////////////////////////

#include <psi/sweater/interleave.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace
{
    using psi::sweater::interleave;
    using psi::sweater::interleave_task;
    using psi::sweater::interleaver;

    using value_t = std::uint32_t;

#if defined( __clang__ )
#   define SWEATER_BENCH_UNPREDICTABLE( c ) __builtin_unpredictable( c )
#else
#   define SWEATER_BENCH_UNPREDICTABLE( c ) ( c )
#endif

    std::uint64_t sink{ 0 };

    template <typename F>
    double ns_per_lookup( std::size_t const lookups, unsigned const reps, F && run )
    {
        double best{ 1e300 };
        for ( unsigned rep{ 0 }; rep < reps; ++rep )
        {
            auto const start{ std::chrono::steady_clock::now() };
            sink += run();
            auto const ns{ std::chrono::duration<double, std::nano>( std::chrono::steady_clock::now() - start ).count() };
            best = std::min( best, ns / double( lookups ) );
        }
        return best;
    }

    std::uint64_t branchy( std::vector<value_t> const & values, std::vector<value_t> const & keys )
    {
        std::uint64_t sum{ 0 };
        for ( auto const key : keys )
            sum += static_cast<std::uint64_t>( std::lower_bound( values.begin(), values.end(), key ) - values.begin() );
        return sum;
    }

    std::uint64_t branchless( std::vector<value_t> const & values, std::vector<value_t> const & keys )
    {
        std::uint64_t sum{ 0 };
        for ( auto const key : keys )
        {
            auto const * first { values.data() };
            auto         length{ values.size() };
            while ( length > 1 )
            {
                auto const half{ length / 2 };
                first   = SWEATER_BENCH_UNPREDICTABLE( first[ half - 1 ] < key ) ? first + half : first;
                length -= half;
            }
            sum += static_cast<std::uint64_t>( first - values.data() ) + ( *first < key );
        }
        return sum;
    }

    template <std::uint32_t G>
    std::uint64_t interleaved( std::vector<value_t> const & values, std::vector<value_t> const & keys, bool const enabled = true )
    {
        std::uint64_t sum{ 0 };
        interleave<G>( keys.size(), [ & ]( interleaver & il, std::size_t const i ) -> interleave_task
        {
            auto const   key   { keys[ i ] };
            auto const * first { values.data() };
            auto         length{ values.size() };
            while ( length > 1 )
            {
                auto const half{ length / 2 };
                co_await il.prefetch( &first[ half - 1 ] );
                first   = SWEATER_BENCH_UNPREDICTABLE( first[ half - 1 ] < key ) ? first + half : first;
                length -= half;
            }
            sum += static_cast<std::uint64_t>( first - values.data() ) + ( *first < key );
        }, enabled );
        return sum;
    }
} // anonymous namespace

int main( int const argc, char const * const argv[] )
{
    std::size_t max_mb { 1024 };
    std::size_t lookups{ 1u << 20 };
    unsigned    reps   { 5 };
    for ( int a{ 1 }; a < argc; ++a )
    {
        if      ( !std::strncmp( argv[ a ], "--max-mb="  , 9  ) ) max_mb  = std::strtoull( argv[ a ] + 9 , nullptr, 10 );
        else if ( !std::strncmp( argv[ a ], "--lookups=" , 10 ) ) lookups = std::strtoull( argv[ a ] + 10, nullptr, 10 );
        else if ( !std::strncmp( argv[ a ], "--reps="    , 7  ) ) reps    = static_cast<unsigned>( std::strtoul( argv[ a ] + 7, nullptr, 10 ) );
        else { std::fprintf( stderr, "usage: %s [--max-mb=M] [--lookups=N] [--reps=R]\n", argv[ 0 ] ); return 1; }
    }

    std::printf( "size\tbranchy\tbranchless\tseq_best\til4\til8\til16\til32\til16_off\tgain\n" );
    for ( std::size_t bytes{ 32 << 10 }; bytes <= max_mb << 20; bytes *= 4 )
    {
        std::vector<value_t> values( bytes / sizeof( value_t ) );
        for ( std::size_t i{ 0 }; i < values.size(); ++i )
            values[ i ] = static_cast<value_t>( 2 * i + 1 );
        std::vector<value_t> keys( lookups );
        std::uint64_t state{ 0x2545F4914F6CDD1DULL };
        for ( auto & key : keys )
        {
            state ^= state << 13; state ^= state >> 7; state ^= state << 17;
            key = static_cast<value_t>( state % ( 2 * values.size() + 1 ) );
        }

        auto const reference{ branchy( values, keys ) };
        auto check{ [ & ]( std::uint64_t const r ) { if ( r != reference ) { std::fprintf( stderr, "ERROR: a method found other positions\n" ); std::exit( 2 ); } return r; } };

        double const t_branchy   { ns_per_lookup( lookups, reps, [ & ] { return check( branchy        ( values, keys ) ); } ) };
        double const t_branchless{ ns_per_lookup( lookups, reps, [ & ] { return check( branchless     ( values, keys ) ); } ) };
        double const t_il4       { ns_per_lookup( lookups, reps, [ & ] { return check( interleaved< 4>( values, keys ) ); } ) };
        double const t_il8       { ns_per_lookup( lookups, reps, [ & ] { return check( interleaved< 8>( values, keys ) ); } ) };
        double const t_il16      { ns_per_lookup( lookups, reps, [ & ] { return check( interleaved<16>( values, keys ) ); } ) };
        double const t_il32      { ns_per_lookup( lookups, reps, [ & ] { return check( interleaved<32>( values, keys ) ); } ) };
        double const t_off       { ns_per_lookup( lookups, reps, [ & ] { return check( interleaved<16>( values, keys, false ) ); } ) };
        double const seq_best    { std::min( t_branchy, t_branchless ) };
        double const il_best     { std::min( { t_il4, t_il8, t_il16, t_il32 } ) };
        if ( bytes >= ( 1u << 20 ) ) std::printf( "%zu MiB", bytes >> 20 ); else std::printf( "%zu KiB", bytes >> 10 );
        std::printf( "\t%.1f\t%.1f\t%.1f\t%.1f\t%.1f\t%.1f\t%.1f\t%.1f\t%.2f\n", t_branchy, t_branchless, seq_best, t_il4, t_il8, t_il16, t_il32, t_off, seq_best / il_best );
        std::fflush( stdout );
    }
    return sink == 42 ? 1 : 0;
}
