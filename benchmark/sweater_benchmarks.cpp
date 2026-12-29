////////////////////////////////////////////////////////////////////////////////
/// The benchmark suite of psi::sweater: the cases that thread pools are
/// usually compared on, written only with sweater's own API.
///
///   recursive fork-join   fib, skynet, nqueens, matmul (a nested spread_the_sweat
///                         per fork). The problem definitions are those of
///                         tzcnt/runtime-benchmarks (Unlicense, public domain):
///                         https://github.com/tzcnt/runtime-benchmarks
///                         skynet also follows https://github.com/atemerev/skynet
///   trees                 a nested tree of coarse leaves (512 x 100 us) and one of
///                         empty leaves: the price of a fork when the work is
///                         worth it, and when there is none
///   flat loops            1024 x 1 us, one empty iteration per thread, and a
///                         memory bound body (STREAM triad) over three array sizes
///   dispatch latency      one fired item: time to its start and to the caller
///                         seeing it done; dispatch() with a future, and
///                         dispatch_lite() with its heap slot and with a slot
///                         of the caller; both again after the pool slept; a
///                         burst fired at a sleeping pool
///
/// TODO (cases that need what is not on master yet):
///   - the hop latency of `co_await shop.schedule()`, one coroutine and 64
///     concurrent ones, needs shop::schedule() (psiha/sweater PR 73)
///   - `interleave<G>()` over array sizes from the L1 to beyond the last level
///     cache needs interleave<G>() (PR 75)
///   - a loop that hands out one index at a time needs spread_each (PR 72)
///
/// Usage:  sweater_benchmarks [--size smoke|default|large] [--runs N]
///                            [--threads N] [--only name,name,...] [--list]
///   smoke    tiny sizes, a few runs: checks that every case runs and computes
///            the right answer. Its times mean nothing.
///   default  the sizes of docs/benchmarks.md
///   large    the full sizes of the published comparisons (seconds per run)
/// Exit status: 0, or 1 if any case computed a wrong result.
///
/// Every case is run once unmeasured and then `runs` times; the table gives the
/// median, the minimum and the range ((max - min) / median) of those runs. The
/// latency cases take a batch of operations per run and report the mean of the
/// batch. Run it on an idle machine; the numbers of a loaded one are noise.
////////////////////////////////////////////////////////////////////////////////
#include <psi/sweater/sweater.hpp>
#include <psi/sweater/threading/cpp/spin_lock.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <thread>
#include <vector>

//------------------------------------------------------------------------------

namespace
{
    using clk = std::chrono::steady_clock;
    using psi::sweater::shop;
    using psi::thrd_lite::cpu_relax;
    using iterations_t = shop::iterations_t;

#define SWEATER_BENCH_STRINGIZE_( x ) #x
#define SWEATER_BENCH_STRINGIZE( x ) SWEATER_BENCH_STRINGIZE_( x )

    enum class level { smoke, normal, large };

    shop *  g_shop   {};
    level   g_level  {};
    unsigned g_runs  {};
    unsigned g_threads{};
    bool    g_failed {};

    // Burns the given time on the calling thread (the stand-in for "work of this long").
    void spin_for( std::chrono::nanoseconds const duration ) noexcept
    {
        auto const end{ clk::now() + duration };
        while ( clk::now() < end ) { cpu_relax(); }
    }

    double seconds_since( clk::time_point const t0 ) noexcept
    {
        return std::chrono::duration<double>( clk::now() - t0 ).count();
    }

    template <typename Pick>
    auto pick( Pick const smoke, Pick const normal, Pick const large ) noexcept
    {
        switch ( g_level ) { case level::smoke: return smoke; case level::normal: return normal; default: return large; }
    }

    // The system's pools size themselves and have no limit to set. A template, so that
    // the call is discarded for a shop that does not have it.
    template <typename Shop>
    void limit_threads( Shop & pool, unsigned const threads ) noexcept
    {
        if constexpr ( requires { pool.set_max_allowed_threads( 1 ); } )
        {
            if ( threads ) { pool.set_max_allowed_threads( static_cast<psi::thrd_lite::hardware_concurrency_t>( threads ) ); }
        }
    }

    // The fork of k children and the wait for all of them.
    template <typename G>
    void fork_join( std::size_t const k, G && g ) noexcept
    {
        g_shop->spread_the_sweat( static_cast<iterations_t>( k ), [&g]( iterations_t const begin, iterations_t const end ) noexcept
        {
            for ( auto i{ begin }; i < end; ++i ) { g( i ); }
        } );
    }

    //--------------------------------------------------------------------------
    // Reporting.
    //--------------------------------------------------------------------------

    std::string format_duration( double const seconds )
    {
        char buf[ 32 ];
        if      ( seconds < 1e-6 ) { std::snprintf( buf, sizeof buf, "%.1f ns", seconds * 1e9 ); }
        else if ( seconds < 1e-3 ) { std::snprintf( buf, sizeof buf, "%.2f us", seconds * 1e6 ); }
        else if ( seconds < 1.0  ) { std::snprintf( buf, sizeof buf, "%.2f ms", seconds * 1e3 ); }
        else                       { std::snprintf( buf, sizeof buf, "%.3f s" , seconds       ); }
        return buf;
    }

    void print_header()
    {
        std::printf( "%-24s %-24s %7s %12s %12s %8s  %s\n", "case", "size", "threads", "median", "min", "range", "note" );
    }

    void report( char const * const name, std::string const & size, std::vector<double> runs, std::string const & note = {} )
    {
        std::ranges::sort( runs );
        auto const median{ ( runs[ ( runs.size() - 1 ) / 2 ] + runs[ runs.size() / 2 ] ) / 2 };
        auto const min   { runs.front() };
        auto const max   { runs.back () };
        std::printf( "%-24s %-24s %7u %12s %12s %7.1f%%  %s\n",
            name, size.c_str(), g_threads, format_duration( median ).c_str(), format_duration( min ).c_str(),
            median > 0 ? ( max - min ) / median * 100 : 0.0, note.c_str() );
        std::fflush( stdout );
    }

    // One unmeasured run, then g_runs measured ones. `run` returns the seconds it measured.
    template <typename Run>
    std::vector<double> measure( Run && run )
    {
        static_cast<void>( run() );
        std::vector<double> times;
        times.reserve( g_runs );
        for ( unsigned i{ 0 }; i < g_runs; ++i ) { times.push_back( run() ); }
        return times;
    }

    void check( bool const ok, char const * const what )
    {
        if ( ok ) { return; }
        std::printf( "ERROR: wrong result in %s\n", what );
        g_failed = true;
    }

    //--------------------------------------------------------------------------
    // Recursive fork-join.
    //--------------------------------------------------------------------------

    std::uint64_t fib( unsigned const n ) noexcept
    {
        if ( n < 2 ) { return n; }
        std::uint64_t x, y;
        fork_join( 2, [&]( std::size_t const i ) noexcept { if ( i == 0 ) { x = fib( n - 1 ); } else { y = fib( n - 2 ); } } );
        return x + y;
    }

    void bench_fib()
    {
        for ( auto const n : pick<std::vector<unsigned>>( { 20 }, { 30, 35 }, { 30, 35, 39 } ) )
        {
            std::uint64_t result{};
            auto const runs{ measure( [&] { auto const t0{ clk::now() }; result = fib( n ); return seconds_since( t0 ); } ) };
            // fib(n) is checked against the value of the recurrence computed iteratively.
            std::uint64_t a{ 0 }, b{ 1 };
            for ( unsigned i{ 0 }; i < n; ++i ) { auto const next{ a + b }; a = b; b = next; }
            check( result == a, "fib" );
            report( "fib", "n=" + std::to_string( n ), runs );
        }
    }

    // Ten children per level, `depth` levels: 10^depth leaves, each returning its number.
    std::uint64_t skynet( unsigned const depth_max, std::uint64_t const base, unsigned const depth ) noexcept
    {
        if ( depth == depth_max ) { return base; }
        std::uint64_t offset{ 1 };
        for ( unsigned i{ 0 }; i < depth_max - depth - 1; ++i ) { offset *= 10; }
        std::array<std::uint64_t, 10> results;
        fork_join( 10, [&]( std::size_t const i ) noexcept { results[ i ] = skynet( depth_max, base + offset * i, depth + 1 ); } );
        std::uint64_t sum{ 0 };
        for ( auto const r : results ) { sum += r; }
        return sum;
    }

    void bench_skynet()
    {
        for ( auto const depth : pick<std::vector<unsigned>>( { 5 }, { 7 }, { 8 } ) )
        {
            std::uint64_t result{};
            auto const runs{ measure( [&] { auto const t0{ clk::now() }; result = skynet( depth, 0, 0 ); return seconds_since( t0 ); } ) };
            std::uint64_t leaves{ 1 };
            for ( unsigned i{ 0 }; i < depth; ++i ) { leaves *= 10; }
            check( result == leaves * ( leaves - 1 ) / 2, "skynet" );
            report( "skynet", "10^" + std::to_string( depth ) + " leaves", runs );
        }
    }

    // The queens that can be placed on an n x n board: the next row's legal squares are the children.
    constexpr unsigned max_queens{ 16 };
    void nqueens( unsigned const n, unsigned const row, std::array<char, max_queens> const placed, std::uint32_t & out ) noexcept
    {
        if ( row == n ) { out = 1; return; }
        std::array<char, max_queens> legal;
        unsigned count{ 0 };
        for ( unsigned y{ 0 }; y < n; ++y )
        {
            bool ok{ true };
            for ( unsigned x{ 0 }; x < row; ++x )
            {
                int const p{ placed[ x ] }, q{ static_cast<int>( y ) }, d{ static_cast<int>( row - x ) };
                if ( q == p || q == p - d || q == p + d ) { ok = false; break; }
            }
            if ( ok ) { legal[ count++ ] = static_cast<char>( y ); }
        }
        if ( count == 0 ) { out = 0; return; }
        std::array<std::uint32_t, max_queens> results;
        fork_join( count, [&]( std::size_t const i ) noexcept
        {
            auto next{ placed };
            next[ row ] = legal[ i ];
            nqueens( n, row + 1, next, results[ i ] );
        } );
        std::uint32_t total{ 0 };
        for ( unsigned i{ 0 }; i < count; ++i ) { total += results[ i ]; }
        out = total;
    }

    void bench_nqueens()
    {
        constexpr std::uint32_t solutions[]{ 0, 1, 0, 0, 2, 10, 4, 40, 92, 352, 724, 2680, 14200, 73712, 365596 };
        for ( auto const n : pick<std::vector<unsigned>>( { 8 }, { 12 }, { 14 } ) )
        {
            std::uint32_t result{};
            auto const runs{ measure( [&] { auto const t0{ clk::now() }; nqueens( n, 0, {}, result ); return seconds_since( t0 ); } ) };
            check( result == solutions[ n ], "nqueens" );
            report( "nqueens", "n=" + std::to_string( n ), runs );
        }
    }

    // Blocked matrix multiplication by halving (c += a * b, n x n blocks of an N x N matrix) down to 32 x 32.
    void matmul_small( int const * const a, int const * const b, int * const c, int const n, int const N ) noexcept
    {
        for ( int i{ 0 }; i < n; ++i )
            for ( int k{ 0 }; k < n; ++k )
            {
                auto const aik{ a[ i * N + k ] };
                for ( int j{ 0 }; j < n; ++j ) { c[ i * N + j ] += aik * b[ k * N + j ]; }
            }
    }

    void matmul( int const * const a, int const * const b, int * const c, int const n, int const N ) noexcept
    {
        if ( n <= 32 ) { matmul_small( a, b, c, n, N ); return; }
        auto const k{ n / 2 };
        // The four quadrants of c are independent; the two halves of the inner dimension are not.
        fork_join( 4, [&]( std::size_t const i ) noexcept
        {
            auto const row{ ( i / 2 ) * k }, col{ ( i % 2 ) * k };
            matmul( a + row * N, b + col, c + row * N + col, k, N );
        } );
        fork_join( 4, [&]( std::size_t const i ) noexcept
        {
            auto const row{ ( i / 2 ) * k }, col{ ( i % 2 ) * k };
            matmul( a + row * N + k, b + k * N + col, c + row * N + col, k, N );
        } );
    }

    void bench_matmul()
    {
        for ( auto const N : pick<std::vector<int>>( { 128 }, { 1024 }, { 1024, 2048 } ) )
        {
            auto const elements{ static_cast<std::size_t>( N ) * static_cast<std::size_t>( N ) };
            std::vector<int> a( elements, 1 ), b( elements, 1 ), c;
            bool ok{ true };
            auto const runs{ measure( [&]
            {
                c.assign( elements, 0 );
                auto const t0{ clk::now() };
                matmul( a.data(), b.data(), c.data(), N, N );
                auto const t{ seconds_since( t0 ) };
                ok = ok && std::ranges::all_of( c, [N]( int const x ) { return x == N; } );
                return t;
            } ) };
            check( ok, "matmul" );
            report( "matmul", std::to_string( N ) + "x" + std::to_string( N ), runs );
        }
    }

    //--------------------------------------------------------------------------
    // Trees: the same fork-join with chosen leaves.
    //--------------------------------------------------------------------------

    std::uint64_t tree( unsigned const fanout, unsigned const depth, std::chrono::nanoseconds const leaf ) noexcept
    {
        if ( depth == 0 ) { if ( leaf.count() ) { spin_for( leaf ); } return 1; }
        std::array<std::uint64_t, 32> results;
        fork_join( fanout, [&]( std::size_t const i ) noexcept { results[ i ] = tree( fanout, depth - 1, leaf ); } );
        std::uint64_t sum{ 0 };
        for ( unsigned i{ 0 }; i < fanout; ++i ) { sum += results[ i ]; }
        return sum;
    }

    void bench_tree( char const * const name, unsigned const fanout, unsigned const depth, std::chrono::nanoseconds const leaf )
    {
        std::uint64_t leaves{ 1 };
        for ( unsigned i{ 0 }; i < depth; ++i ) { leaves *= fanout; }
        std::uint64_t result{};
        auto const runs{ measure( [&] { auto const t0{ clk::now() }; result = tree( fanout, depth, leaf ); return seconds_since( t0 ); } ) };
        check( result == leaves, name );
        auto const median{ [&] { auto r{ runs }; std::ranges::sort( r ); return r[ r.size() / 2 ]; }() };
        char note[ 64 ]{};
        if ( leaf.count() == 0 ) { std::snprintf( note, sizeof note, "%.0f ns per leaf", median / static_cast<double>( leaves ) * 1e9 ); }
        report( name, std::to_string( leaves ) + " leaves x " + ( leaf.count() ? std::to_string( leaf.count() / 1000 ) + " us" : "empty" ), runs, note );
    }

    void bench_tree_coarse() { bench_tree( "tree_coarse", 8, 3, std::chrono::microseconds{ 100 } ); }
    void bench_tree_empty () { bench_tree( "tree_empty" , 16, pick( 2u, 3u, 3u ), std::chrono::nanoseconds{ 0 } ); }

    //--------------------------------------------------------------------------
    // Flat loops.
    //--------------------------------------------------------------------------

    void bench_loop_1us()
    {
        constexpr iterations_t n{ 1024 };
        std::atomic<std::uint32_t> done{};
        auto const runs{ measure( [&]
        {
            done.store( 0, std::memory_order_relaxed );
            auto const t0{ clk::now() };
            g_shop->spread_the_sweat( n, [&done]( iterations_t const begin, iterations_t const end ) noexcept
            {
                for ( auto i{ begin }; i < end; ++i ) { spin_for( std::chrono::microseconds{ 1 } ); }
                done.fetch_add( end - begin, std::memory_order_relaxed );
            } );
            return seconds_since( t0 );
        } ) };
        check( done.load() == n, "loop_1us" );
        report( "loop_1us", "1024 x 1 us", runs, "ideal: serial time / threads" );
    }

    // `spreads` back to back spreads of one empty iteration per thread: the price of a parallel loop itself.
    void bench_loop_empty()
    {
        auto const spreads{ pick( 50u, 2000u, 20000u ) };
        auto const n      { static_cast<iterations_t>( g_threads ) };
        std::atomic<std::uint32_t> done{};
        auto const runs{ measure( [&]
        {
            done.store( 0, std::memory_order_relaxed );
            auto const t0{ clk::now() };
            for ( unsigned i{ 0 }; i < spreads; ++i )
            {
                g_shop->spread_the_sweat( n, [&done]( iterations_t const begin, iterations_t const end ) noexcept
                {
                    done.fetch_add( end - begin, std::memory_order_relaxed );
                } );
            }
            return seconds_since( t0 ) / spreads;
        } ) };
        check( done.load() == n * spreads, "loop_empty" );
        report( "loop_empty", std::to_string( n ) + " iterations", runs, "per spread" );
    }

    // STREAM triad, a[i] = b[i] + k * c[i], over arrays that together take `bytes`.
    void bench_loop_triad()
    {
        for ( auto const mib : pick<std::vector<std::size_t>>( { 1 }, { 1, 16, 256 }, { 1, 16, 256 } ) )
        {
            auto const n{ mib * 1024 * 1024 / ( 3 * sizeof( double ) ) };
            std::vector<double> a( n, 0.0 ), b( n, 1.0 ), c( n, 2.0 );
            auto const runs{ measure( [&]
            {
                auto const t0{ clk::now() };
                g_shop->spread_the_sweat( static_cast<iterations_t>( n ), [&]( iterations_t const begin, iterations_t const end ) noexcept
                {
                    for ( auto i{ begin }; i < end; ++i ) { a[ i ] = b[ i ] + 3.0 * c[ i ]; }
                } );
                return seconds_since( t0 );
            } ) };
            check( a.front() == 7.0 && a[ n / 2 ] == 7.0 && a.back() == 7.0, "loop_triad" );
            auto r{ runs }; std::ranges::sort( r );
            char note[ 64 ];
            std::snprintf( note, sizeof note, "%.1f GB/s", static_cast<double>( 3 * n * sizeof( double ) ) / r[ r.size() / 2 ] / 1e9 );
            report( "loop_triad", std::to_string( mib ) + " MiB", runs, note );
        }
    }

    //--------------------------------------------------------------------------
    // Dispatch latency.
    //--------------------------------------------------------------------------

    template <typename F>
    void fire( F && f ) noexcept
    {
        while ( !g_shop->fire_and_forget( f ) ) { std::this_thread::yield(); }
    }

    enum class until { starts, done };

    // One item fired from the calling thread, which waits (spinning) for it.
    // `gap` is how long the pool is left alone before each item, so that its
    // workers have gone to sleep when the gap is long.
    void bench_fire( char const * const name, until const what, std::chrono::microseconds const gap, unsigned const batch )
    {
        std::atomic<std::int64_t> started_at{ 0 };
        std::atomic<bool>         finished  { false };
        auto const runs{ measure( [&]
        {
            double total{ 0 };
            for ( unsigned i{ 0 }; i < batch; ++i )
            {
                if ( gap.count() ) { std::this_thread::sleep_for( gap ); }
                finished.store( false, std::memory_order_relaxed );
                auto const t0{ clk::now() };
                fire( [&]() noexcept
                {
                    started_at.store( clk::now().time_since_epoch().count(), std::memory_order_relaxed );
                    finished.store( true, std::memory_order_release );
                } );
                while ( !finished.load( std::memory_order_acquire ) ) { cpu_relax(); }
                auto const t1{ clk::now() };
                total += what == until::starts
                    ? std::chrono::duration<double>( clk::time_point{ clk::duration{ started_at.load( std::memory_order_relaxed ) } } - t0 ).count()
                    : std::chrono::duration<double>( t1 - t0 ).count();
            }
            return total / batch;
        } ) };
        report( name, gap.count() ? "after " + std::to_string( gap.count() ) + " us idle" : "back to back", runs, "per item" );
    }

    void bench_fire_to_start     () { bench_fire( "fire_to_start"    , until::starts, std::chrono::microseconds{ 0 }   , pick( 50u, 2000u, 20000u ) ); }
    void bench_fire_roundtrip    () { bench_fire( "fire_roundtrip"   , until::done  , std::chrono::microseconds{ 0 }   , pick( 50u, 2000u, 20000u ) ); }
    void bench_fire_cold_to_start() { bench_fire( "fire_to_start"    , until::starts, std::chrono::microseconds{ 5000 }, pick( 5u, 20u, 100u ) ); }
    void bench_fire_cold_roundtrip(){ bench_fire( "fire_roundtrip"   , until::done  , std::chrono::microseconds{ 5000 }, pick( 5u, 20u, 100u ) ); }

    void bench_dispatch()
    {
        auto const batch{ pick( 50u, 2000u, 20000u ) };
        auto const runs{ measure( [&]
        {
            auto const t0{ clk::now() };
            int sum{ 0 };
            for ( unsigned i{ 0 }; i < batch; ++i ) { sum += g_shop->dispatch( []() noexcept { return 1; } ).get(); }
            check( sum == static_cast<int>( batch ), "dispatch" );
            return seconds_since( t0 ) / batch;
        } ) };
        report( "dispatch_roundtrip", "dispatch() + get()", runs, "per item, with the future" );
    }

    void bench_dispatch_lite()
    {
        auto const batch{ pick( 50u, 2000u, 20000u ) };
        auto const runs{ measure( [&]
        {
            auto const t0{ clk::now() };
            int sum{ 0 };
            for ( unsigned i{ 0 }; i < batch; ++i ) { sum += g_shop->dispatch_lite( []() noexcept { return 1; } ).get(); }
            check( sum == static_cast<int>( batch ), "dispatch_lite" );
            return seconds_since( t0 ) / batch;
        } ) };
        report( "dispatch_lite_roundtrip", "dispatch_lite() + get()", runs, "per item, with the heap slot" );
    }

    // The result goes into a slot on this stack frame, reused by every item.
    void bench_dispatch_slot()
    {
        auto const batch{ pick( 50u, 2000u, 20000u ) };
        psi::thrd_lite::result_slot<int> slot;
        auto const runs{ measure( [&]
        {
            auto const t0{ clk::now() };
            int sum{ 0 };
            for ( unsigned i{ 0 }; i < batch; ++i )
            {
                g_shop->dispatch_lite( slot, []() noexcept { return 1; } );
                sum += slot.get();
            }
            check( sum == static_cast<int>( batch ), "dispatch_slot" );
            return seconds_since( t0 ) / batch;
        } ) };
        report( "dispatch_slot_roundtrip", "slot + get()", runs, "per item, with the caller's slot" );
    }

    // `burst` tiny items fired at once at a pool that has been idle: the time
    // until all of them have run.
    void bench_idle_burst()
    {
        auto const burst{ pick( 16u, 64u, 64u ) };
        auto const batch{ pick( 3u, 10u, 50u ) };
        std::atomic<unsigned> done{};
        auto const runs{ measure( [&]
        {
            double total{ 0 };
            for ( unsigned b{ 0 }; b < batch; ++b )
            {
                std::this_thread::sleep_for( std::chrono::milliseconds{ 5 } );
                done.store( 0, std::memory_order_relaxed );
                auto const t0{ clk::now() };
                for ( unsigned i{ 0 }; i < burst; ++i )
                {
                    fire( [&done]() noexcept { spin_for( std::chrono::microseconds{ 1 } ); done.fetch_add( 1, std::memory_order_release ); } );
                }
                while ( done.load( std::memory_order_acquire ) != burst ) { cpu_relax(); }
                total += seconds_since( t0 );
            }
            return total / batch;
        } ) };
        report( "idle_burst", std::to_string( burst ) + " x 1 us after 5 ms idle", runs, "per burst" );
    }

    //--------------------------------------------------------------------------

    // The spread of the Windows thread pool shop blocks its thread until the other
    // chunks are done and does not run queued ones meanwhile. Deep nesting uses
    // up the threads of the pool and never finishes.
    constexpr bool spread_blocks_pool_thread{ std::string_view{ SWEATER_BENCH_STRINGIZE( PSI_SWEATER_IMPL ) } == "windows" };

    struct bench_case { char const * name; void (*run)(); bool nests_deeply{ false }; bool fires{ false }; };
    constexpr bench_case cases[]
    {
        { "fib"                    , &bench_fib                 , true },
        { "skynet"                 , &bench_skynet              , true },
        { "nqueens"                , &bench_nqueens             , true },
        { "matmul"                 , &bench_matmul              , true },
        { "tree_coarse"            , &bench_tree_coarse         },
        { "tree_empty"             , &bench_tree_empty          },
        { "loop_1us"               , &bench_loop_1us            },
        { "loop_empty"             , &bench_loop_empty          },
        { "loop_triad"             , &bench_loop_triad          },
        { "fire_to_start"          , &bench_fire_to_start       , false, true },
        { "fire_roundtrip"         , &bench_fire_roundtrip      , false, true },
        { "fire_to_start_cold"     , &bench_fire_cold_to_start  , false, true },
        { "fire_roundtrip_cold"    , &bench_fire_cold_roundtrip , false, true },
        { "dispatch_roundtrip"     , &bench_dispatch            , false, true },
        { "dispatch_lite_roundtrip", &bench_dispatch_lite       , false, true },
        { "dispatch_slot_roundtrip", &bench_dispatch_slot       , false, true },
        { "idle_burst"             , &bench_idle_burst          , false, true },
    };

    bool selected( std::string_view const only, std::string_view const name )
    {
        if ( only.empty() ) { return true; }
        for ( std::size_t pos{ 0 }; pos <= only.size(); )
        {
            auto const comma{ only.find( ',', pos ) };
            auto const end  { comma == std::string_view::npos ? only.size() : comma };
            if ( only.substr( pos, end - pos ) == name ) { return true; }
            pos = end + 1;
        }
        return false;
    }
} // anonymous namespace

namespace
{
    // The whole text must be a non-negative number: a sign, a letter or nothing
    // at all is refused instead of turning into some huge unsigned value.
    bool parse_count( std::string_view const text, unsigned & count ) noexcept
    {
        auto const [ end, error ]{ std::from_chars( text.data(), text.data() + text.size(), count ) };
        return error == std::errc{} && end == text.data() + text.size();
    }
} // anonymous namespace

int main( int argc, char * argv[] )
{
    std::string_view only;
    unsigned requested_runs{ 0 };
    unsigned requested_threads{ 0 };
    g_level = level::normal;
    for ( int i{ 1 }; i < argc; ++i )
    {
        std::string_view arg{ argv[ i ] };
        auto const value{ [&]() -> std::string_view
        {   // "--name=value" or "--name value"
            auto const eq{ arg.find( '=' ) };
            if ( eq != std::string_view::npos ) { return arg.substr( eq + 1 ); }
            return i + 1 < argc ? std::string_view{ argv[ ++i ] } : std::string_view{};
        } };
        if      ( arg.starts_with( "--size"    ) ) { auto const v{ value() }; g_level = v == "smoke" ? level::smoke : v == "large" ? level::large : level::normal; }
        else if ( arg.starts_with( "--runs"    ) ) { if ( !parse_count( value(), requested_runs    ) ) { std::printf( "--runs needs a number\n"    ); return 2; } }
        else if ( arg.starts_with( "--threads" ) ) { if ( !parse_count( value(), requested_threads ) ) { std::printf( "--threads needs a number\n" ); return 2; } }
        else if ( arg.starts_with( "--only"    ) ) { only = value(); }
        else if ( arg == "--list" ) { for ( auto const & c : cases ) { std::printf( "%s\n", c.name ); } return 0; }
        else { std::printf( "usage: sweater_benchmarks [--size smoke|default|large] [--runs N] [--threads N] [--only a,b] [--list]\n" ); return 2; }
    }
    g_runs = requested_runs ? requested_runs : pick( 3u, 7u, 11u );

    auto const owned{ std::make_unique<shop>() };
    g_shop = owned.get();
    limit_threads( *g_shop, requested_threads );
    g_threads = g_shop->number_of_workers();

    std::printf( "sweater benchmarks: implementation %s, size %s, %u runs (+1 unmeasured), %u threads\n",
        SWEATER_BENCH_STRINGIZE( PSI_SWEATER_IMPL ), g_level == level::smoke ? "smoke" : g_level == level::large ? "large" : "default", g_runs, g_threads );
#ifndef NDEBUG
    std::printf( "WARNING: not an optimised build (NDEBUG is not defined): the times mean little\n" );
#endif
    print_header();
    // The libuv shop needs a loop for fired items, and has none here.
    auto const takes_fired_items{ g_shop->fire_and_forget( []() noexcept {} ) };
    for ( auto const & c : cases )
    {
        if ( !selected( only, c.name ) ) { continue; }
        if ( c.fires && !takes_fired_items ) { std::printf( "%-24s skipped: this pool takes no fired items without a loop\n", c.name ); continue; }
        if ( spread_blocks_pool_thread && c.nests_deeply ) { std::printf( "%-24s skipped: deeply nested spreads do not finish on this pool\n", c.name ); continue; }
        c.run();
    }
    return g_failed ? 1 : 0;
}
