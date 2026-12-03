////////////////////////////////////////////////////////////////////////////////
/// This benchmark compares the generic pool with the platform's own pool.
///
/// `sweater_platform_bench --impl=generic|native [--only=a,b] [--reps-scale=F]`
/// runs the scenarios below on psi::sweater::generic::shop or on the
/// platform's native shop (the Windows thread pool, GCD on Apple), one impl per
/// process, so that an A/B alternates processes. One line per result:
/// `scenario [params] key=value ...`; a line starting with ERROR is a failed
/// check (a lost or repeated iteration, a wait that hit its deadline: the
/// process then exits with 3).
///
///   fire         N no-op fire_and_forget items: submit and completion ns/item.
///   fire_latency one item fired into an idle pool after a gap (20 us: workers
///                may still spin; 3 ms: they sleep): ns from the call to the
///                item's start, and to the submitter seeing it done.
///   spread_noop  no-op spreads of P (= number_of_workers()) and 1024
///                iterations, and of 10M: the cost of the spread itself.
///   spread_work  W1: P iterations of 20 us; W2: 1024 of 1 us; W3: one spread
///                of 1000 x 10 us; ns per spread, speedup over the same work on
///                the calling thread, threads that took part.
///   nested       N1: depth 2, fan-out P, 20 us leaves; N2: depth 3, fan-out
///                8, 5 us leaves (every leaf counted).
///   concurrent   4 and 12 outside threads spreading W1 at once.
///   saturated    every participant held by a spread of blocking parts while
///                100k and 600k items are fired: submit ns/item, and how long
///                the pool takes to run them once the hold ends.
///   idle_cpu     CPU time the process burns in a second of doing nothing,
///                right after a burst of work.
///   paced        a mostly idle pool: a spread of P x 2 us every 2 ms (500 of
///                them), and one fired 2 us item every 1 ms (1000): latency
///                and CPU time per spread/item beyond the caller's own.
///
/// Options: --worker-spin=N / --caller-spin=N (the generic shop's spin
/// counts), --threads=N (its set_max_allowed_threads()), --qos=high|eco (the
/// process's power throttling on Windows).
///
/// Work is spin_work(), calibrated on the calling thread at start-up (on a
/// hybrid CPU an efficiency core takes longer for the same work: speedup is
/// against the calling thread).
////////////////////////////////////////////////////////////////////////////////
#include <psi/sweater/impls/generic.hpp>
#if defined( _WIN32 )
#   include <psi/sweater/impls/windows.hpp>
#elif defined( __APPLE__ )
#   include <psi/sweater/impls/apple.hpp>
#endif
#include <psi/sweater/dispatch_tracking.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#if defined( _WIN32 )
#   include <windows.h>
#else
#   include <sys/resource.h>
#   include <time.h>
#   include <unistd.h>
#endif
//------------------------------------------------------------------------------
namespace
{
//------------------------------------------------------------------------------

using clk          = std::chrono::steady_clock;
using iterations_t = std::uint32_t;

double to_ns( clk::duration const d ) noexcept { return std::chrono::duration<double, std::nano>( d ).count(); }

[[ noreturn ]] void fail( std::string_view const what )
{
    std::println( "ERROR {}", what );
    std::fflush( stdout );
    std::_Exit( 3 );
}

// Waits for a condition, polling; failing (and ending the process) at the
// deadline, so that a hang is a failed row and not a stuck process.
template <typename Condition>
void wait_until( Condition const & condition, char const * const what, std::chrono::seconds const deadline = std::chrono::seconds{ 60 } )
{
    auto const give_up{ clk::now() + deadline };
    while ( !condition() )
    {
        if ( clk::now() > give_up )
            fail( what );
        std::this_thread::yield();
    }
}

struct summary { double p50, p90, p99, max, mean; };

summary summarize( std::vector<double> v )
{
    if ( v.empty() )
        return {};
    std::sort( v.begin(), v.end() );
    auto const at{ [ & ]( double const q ) { return v[ std::min( v.size() - 1, static_cast<std::size_t>( q * static_cast<double>( v.size() ) ) ) ]; } };
    double sum{ 0 };
    for ( auto const x : v ) sum += x;
    return { at( 0.50 ), at( 0.90 ), at( 0.99 ), v.back(), sum / static_cast<double>( v.size() ) };
}

std::string fmt( char const * const prefix, summary const & s )
{
    return std::format( "{0}_p50={1:.0f} {0}_p90={2:.0f} {0}_p99={3:.0f} {0}_max={4:.0f} {0}_mean={5:.0f}", prefix, s.p50, s.p90, s.p99, s.max, s.mean );
}

// CPU time of the whole process and of the calling thread, in ns.
struct cpu_times { double process, thread; };
cpu_times cpu_now() noexcept;
#if !defined( _WIN32 )
cpu_times cpu_now() noexcept
{
    timespec p, t;
    ::clock_gettime( CLOCK_PROCESS_CPUTIME_ID, &p );
    ::clock_gettime( CLOCK_THREAD_CPUTIME_ID , &t );
    return { p.tv_sec * 1e9 + p.tv_nsec, t.tv_sec * 1e9 + t.tv_nsec };
}
#endif

// CPU cycles of the process and of the calling thread (Windows only: its
// CPU times above are accounted in clock ticks, cycles are exact).
struct cpu_cycles { double process, thread; };
cpu_cycles cycles_now() noexcept
{
#if defined( _WIN32 )
    ULONG64 p{ 0 }, t{ 0 };
    ::QueryProcessCycleTime( ::GetCurrentProcess(), &p );
    ::QueryThreadCycleTime ( ::GetCurrentThread (), &t );
    return { static_cast<double>( p ), static_cast<double>( t ) };
#else
    return { 0, 0 };
#endif
}

#if defined( _WIN32 )
// From the cycle counts: Windows accounts its CPU times (GetProcessTimes())
// in clock ticks, which is useless at this scale.
double cycles_per_ns_for_cpu_times();
cpu_times cpu_now() noexcept
{
    auto const c{ cycles_now() };
    auto const rate{ cycles_per_ns_for_cpu_times() };
    return { c.process / rate, c.thread / rate };
}
#endif

// Sleeps for about `us` microseconds: a high resolution timer on Windows
// (whose plain Sleep() is at the mercy of the timer resolution).
void pause_for( std::uint32_t const us )
{
#if defined( _WIN32 )
    static thread_local HANDLE const timer{ ::CreateWaitableTimerExW( nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS ) };
    LARGE_INTEGER due;
    due.QuadPart = -static_cast<LONGLONG>( us ) * 10;
    ::SetWaitableTimer( timer, &due, 0, nullptr, nullptr, false );
    ::WaitForSingleObject( timer, INFINITE );
#else
    std::this_thread::sleep_for( std::chrono::microseconds{ us } );
#endif
}

void busy_for( std::uint32_t const us ) noexcept
{
    auto const until{ clk::now() + std::chrono::microseconds{ us } };
    while ( clk::now() < until ) {}
}

// spin_work( n ) takes about n ns on the thread that calibrated it.
double spin_iterations_per_ns{ 1 };
std::atomic<std::uint64_t> spin_sink{ 0 };

BOOST_NOINLINE void spin_work( double const ns ) noexcept
{
    auto const n{ static_cast<std::uint64_t>( ns * spin_iterations_per_ns ) };
    std::uint64_t x{ 0x9E3779B97F4A7C15ull };
    for ( std::uint64_t i{ 0 }; i < n; ++i )
    {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    }
    spin_sink.fetch_add( x & 1, std::memory_order_relaxed );
}

// The rate at which the cycle counters above count (the TSC's, on x86).
double cycles_per_ns{ 0 };

#if defined( _WIN32 )
double cycles_per_ns_for_cpu_times() { return cycles_per_ns; }
#endif

void calibrate()
{
    {
        auto const y0{ cycles_now() };
        auto const t0{ clk::now() };
        busy_for( 20'000 );
        cycles_per_ns = ( cycles_now().thread - y0.thread ) / to_ns( clk::now() - t0 );
    }
    spin_iterations_per_ns = 1;
    for ( int round{ 0 }; round < 3; ++round )
    {
        auto const t0{ clk::now() };
        spin_work( 20'000'000 );
        auto const ns{ to_ns( clk::now() - t0 ) };
        spin_iterations_per_ns *= 20'000'000 / ns;
    }
}

// The threads that ran a part of the current spread.
struct participation
{
    static constexpr unsigned max_threads{ 4096 };
    std::atomic<std::uint32_t> seen[ max_threads ]{};
    std::atomic<unsigned>      next_slot{ 0 };
    std::atomic<unsigned>      count{ 0 };
    std::uint32_t              epoch{ 0 };

    unsigned slot() noexcept
    {
        static thread_local unsigned my_slot{ next_slot.fetch_add( 1, std::memory_order_relaxed ) % max_threads };
        return my_slot;
    }
    void begin() noexcept { ++epoch; count.store( 0, std::memory_order_relaxed ); }
    void note () noexcept
    {
        auto & s{ seen[ slot() ] };
        if ( s.load( std::memory_order_relaxed ) != epoch && s.exchange( epoch, std::memory_order_relaxed ) != epoch )
            count.fetch_add( 1, std::memory_order_relaxed );
    }
}; // struct participation
participation participants;

double reps_scale{ 1 };
std::uint32_t reps( std::uint32_t const n ) noexcept { return std::max<std::uint32_t>( 1, static_cast<std::uint32_t>( n * reps_scale ) ); }

//------------------------------------------------------------------------------

// Fires an item: false if the shop refused it. GCD's fire_and_forget() returns
// nothing (it never refuses).
template <typename Shop, typename Work>
bool fired( Shop & shop, Work const & work ) noexcept
{
    if constexpr ( std::is_void_v< decltype( shop.fire_and_forget( work ) ) > )
    {
        shop.fire_and_forget( work );
        return true;
    }
    else
        return shop.fire_and_forget( work );
}

template <typename Shop>
void fire( Shop & shop, std::uint32_t const n )
{
    std::atomic<std::uint32_t> done{ 0 };
    auto const work{ [ &done ]() noexcept { done.fetch_add( 1, std::memory_order_relaxed ); } };
    for ( std::uint32_t i{ 0 }; i < n / 10; ++i ) while ( !fired( shop, work ) ) std::this_thread::yield();
    wait_until( [ & ] { return done.load( std::memory_order_acquire ) == n / 10; }, "fire warm-up did not complete" );
    done.store( 0, std::memory_order_relaxed );
    pause_for( 5000 );

    auto const t0{ clk::now() };
    for ( std::uint32_t i{ 0 }; i < n; ++i ) while ( !fired( shop, work ) ) std::this_thread::yield();
    auto const t1{ clk::now() };
    wait_until( [ & ] { return done.load( std::memory_order_acquire ) == n; }, "fired items did not complete" );
    auto const t2{ clk::now() };
    std::println( "fire [n={}] submit_ns_per_item={:.1f} completion_ns_per_item={:.1f}", n, to_ns( t1 - t0 ) / n, to_ns( t2 - t0 ) / n );
}

template <typename Shop>
void fire_latency( Shop & shop, std::uint32_t const gap_us, std::uint32_t const samples )
{
    std::vector<double> start, done_seen;
    start.reserve( samples ); done_seen.reserve( samples );
    for ( std::uint32_t i{ 0 }; i < samples; ++i )
    {
        if ( gap_us < 1000 ) busy_for( gap_us ); else pause_for( gap_us );
        std::atomic<std::int64_t> started{ 0 };
        std::atomic<bool        > done   { false };
        auto const t0{ clk::now() };
        shop.fire_and_forget( [ & ]() noexcept
        {
            started.store( clk::now().time_since_epoch().count(), std::memory_order_relaxed );
            done.store( true, std::memory_order_release );
        } );
        wait_until( [ & ] { return done.load( std::memory_order_acquire ); }, "a fired item did not run" );
        auto const t1{ clk::now() };
        start    .push_back( to_ns( clk::time_point{ clk::duration{ started.load( std::memory_order_relaxed ) } } - t0 ) );
        done_seen.push_back( to_ns( t1 - t0 ) );
    }
    std::println( "fire_latency [gap_us={} samples={}] {} {}", gap_us, samples, fmt( "start_ns", summarize( start ) ), fmt( "done_ns", summarize( done_seen ) ) );
}

template <typename Shop, typename Body>
summary timed_spreads( Shop & shop, iterations_t const iterations, std::uint32_t const count, Body const & body, double & participants_mean )
{
    std::vector<double> t;
    t.reserve( count );
    double participants_sum{ 0 };
    for ( std::uint32_t r{ 0 }; r < count + count / 10 + 1; ++r )
    {
        participants.begin();
        auto const t0{ clk::now() };
        shop.spread_the_sweat( iterations, [ & ]( iterations_t const b, iterations_t const e ) noexcept { participants.note(); body( b, e ); } );
        auto const ns{ to_ns( clk::now() - t0 ) };
        if ( r > count / 10 ) // past the warm-up
        {
            t.push_back( ns );
            participants_sum += participants.count.load( std::memory_order_relaxed );
        }
    }
    participants_mean = participants_sum / static_cast<double>( t.size() );
    return summarize( std::move( t ) );
}

template <typename Shop>
void spread_noop( Shop & shop, iterations_t const iterations, std::uint32_t const count )
{
    std::atomic<std::uint64_t> covered{ 0 };
    double p;
    auto const s{ timed_spreads( shop, iterations, count, [ & ]( iterations_t const b, iterations_t const e ) noexcept { covered.fetch_add( e - b, std::memory_order_relaxed ); }, p ) };
    auto const runs{ count + count / 10 + 1 };
    if ( covered.load() != std::uint64_t{ iterations } * runs )
        fail( std::format( "spread_noop [iterations={}] covered {} of {} iterations", iterations, covered.load(), std::uint64_t{ iterations } * runs ) );
    std::println( "spread_noop [iterations={} spreads={}] {} participants_mean={:.2f}", iterations, count, fmt( "ns", s ), p );
}

template <typename Shop>
void spread_work( Shop & shop, char const * const id, iterations_t const iterations, double const ns_per_iteration, std::uint32_t const count )
{
    auto const serial_t0{ clk::now() };
    for ( iterations_t i{ 0 }; i < iterations; ++i ) spin_work( ns_per_iteration );
    auto const serial{ to_ns( clk::now() - serial_t0 ) };
    double p;
    auto const s{ timed_spreads( shop, iterations, count, [ & ]( iterations_t const b, iterations_t const e ) noexcept { for ( auto i{ b }; i < e; ++i ) spin_work( ns_per_iteration ); }, p ) };
    std::println( "spread_work [{} iterations={} ns_per_iteration={:.0f} spreads={}] {} speedup_p50={:.2f} participants_mean={:.2f}", id, iterations, ns_per_iteration, count, fmt( "ns", s ), serial / s.p50, p );
}

template <typename Shop>
void nested( Shop & shop, char const * const id, unsigned const depth, iterations_t const fan_out, double const leaf_ns, std::uint32_t const count )
{
    std::atomic<std::uint64_t> leaves{ 0 };
    std::uint64_t expected{ 1 };
    for ( unsigned d{ 0 }; d < depth; ++d ) expected *= fan_out;
    auto const level{ [ & ]( this auto const & self, unsigned const d ) -> void
    {
        shop.spread_the_sweat( fan_out, [ & ]( iterations_t const b, iterations_t const e ) noexcept
        {
            participants.note();
            for ( auto i{ b }; i < e; ++i )
            {
                if ( d + 1 == depth ) { spin_work( leaf_ns ); leaves.fetch_add( 1, std::memory_order_relaxed ); }
                else                  { self( d + 1 ); }
            }
        } );
    } };
    std::vector<double> t;
    double participants_sum{ 0 };
    for ( std::uint32_t r{ 0 }; r < count + 1; ++r )
    {
        leaves.store( 0 );
        participants.begin();
        auto const t0{ clk::now() };
        level( 0 );
        auto const ns{ to_ns( clk::now() - t0 ) };
        if ( leaves.load() != expected )
            fail( std::format( "nested [{}] ran {} of {} leaves", id, leaves.load(), expected ) );
        if ( r ) { t.push_back( ns ); participants_sum += participants.count.load(); }
    }
    auto const serial{ static_cast<double>( expected ) * leaf_ns };
    auto const s{ summarize( t ) };
    std::println( "nested [{} depth={} fan_out={} leaf_ns={:.0f} spreads={}] {} speedup_p50={:.2f} participants_mean={:.2f}", id, depth, fan_out, leaf_ns, count, fmt( "ns", s ), serial / s.p50, participants_sum / count );
}

template <typename Shop>
void concurrent( Shop & shop, unsigned const threads, iterations_t const iterations, double const ns_per_iteration, std::uint32_t const count )
{
    std::vector<std::vector<double>> per_thread( threads );
    std::atomic<unsigned> ready{ 0 };
    std::atomic<bool    > go   { false };
    std::atomic<std::uint64_t> covered{ 0 };
    std::vector<std::thread> pool;
    for ( unsigned t{ 0 }; t < threads; ++t )
    {
        pool.emplace_back( [ &, t ]
        {
            per_thread[ t ].reserve( count );
            ready.fetch_add( 1 );
            while ( !go.load( std::memory_order_acquire ) ) std::this_thread::yield();
            for ( std::uint32_t r{ 0 }; r < count; ++r )
            {
                auto const t0{ clk::now() };
                shop.spread_the_sweat( iterations, [ & ]( iterations_t const b, iterations_t const e ) noexcept
                {
                    for ( auto i{ b }; i < e; ++i ) spin_work( ns_per_iteration );
                    covered.fetch_add( e - b, std::memory_order_relaxed );
                } );
                per_thread[ t ].push_back( to_ns( clk::now() - t0 ) );
            }
        } );
    }
    wait_until( [ & ] { return ready.load() == threads; }, "concurrent: threads did not start" );
    auto const t0{ clk::now() };
    go.store( true, std::memory_order_release );
    for ( auto & t : pool ) t.join();
    auto const wall{ to_ns( clk::now() - t0 ) };
    if ( covered.load() != std::uint64_t{ threads } * count * iterations )
        fail( std::format( "concurrent [threads={}] covered {} iterations", threads, covered.load() ) );
    std::vector<double> all;
    for ( auto const & v : per_thread ) all.insert( all.end(), v.begin(), v.end() );
    auto const work_ns{ static_cast<double>( threads ) * count * iterations * ns_per_iteration };
    std::println( "concurrent [threads={} iterations={} ns_per_iteration={:.0f} spreads_each={}] {} wall_ns={:.0f} throughput_speedup={:.2f}", threads, iterations, ns_per_iteration, count, fmt( "ns", summarize( all ) ), wall, work_ns / wall );
}

template <typename Shop>
void saturated( Shop & shop, unsigned const hold, std::uint32_t const n )
{
    std::atomic<bool         > release{ false };
    std::atomic<unsigned     > started{ 0 };
    std::atomic<std::uint32_t> done   { 0 };
    std::thread holder{ [ & ]
    {
        shop.spread_the_sweat( hold, [ & ]( iterations_t const b, iterations_t const e ) noexcept
        {
            started.fetch_add( e - b, std::memory_order_release );
            while ( !release.load( std::memory_order_acquire ) ) std::this_thread::sleep_for( std::chrono::microseconds{ 50 } );
        } );
    } };
    auto const give_up{ clk::now() + std::chrono::milliseconds{ 500 } };
    while ( started.load( std::memory_order_acquire ) != hold && clk::now() < give_up ) std::this_thread::yield();
    auto const held{ started.load( std::memory_order_acquire ) };

    // Not retried: a refused item would wait for the hold, which ends only
    // after the loop.
    auto const work{ [ &done ]() noexcept { done.fetch_add( 1, std::memory_order_relaxed ); } };
    std::uint32_t refused{ 0 };
    auto const t0{ clk::now() };
    for ( std::uint32_t i{ 0 }; i < n; ++i ) refused += !fired( shop, work );
    auto const t1{ clk::now() };
    release.store( true, std::memory_order_release );
    holder.join();
    auto const t2{ clk::now() };
    auto const give_up_draining{ t2 + std::chrono::seconds{ 30 } };
    while ( done.load( std::memory_order_acquire ) != n - refused )
    {
        if ( clk::now() > give_up_draining )
            fail( std::format( "saturated [n={}]: {} items not run 30 s after the hold ended", n, n - refused - done.load() ) );
        std::this_thread::yield();
    }
    auto const t3{ clk::now() };
    if ( refused )
        std::println( "ERROR saturated [n={}]: {} items refused", n, refused );
    std::println( "saturated [n={} hold={}] held={} refused={} submit_ns_per_item={:.1f} drain_ms_after_release={:.2f}", n, hold, held, refused, to_ns( t1 - t0 ) / n, to_ns( t3 - t2 ) / 1e6 );
}

void idle_cpu( char const * const after )
{
    auto const c0{ cpu_now() }; auto const y0{ cycles_now() };
    auto const t0{ clk::now() };
    pause_for( 1'000'000 );
    auto const wall{ to_ns( clk::now() - t0 ) };
    auto const c1{ cpu_now() }; auto const y1{ cycles_now() };
    std::println( "idle_cpu [after={}] wall_ms={:.0f} process_cpu_ms={:.3f} process_mcycles={:.3f}", after, wall / 1e6, ( c1.process - c0.process ) / 1e6, ( y1.process - y0.process ) / 1e6 );
}

template <typename Shop>
void paced_spreads( Shop & shop, iterations_t const iterations, double const ns_per_iteration, std::uint32_t const period_us, std::uint32_t const count )
{
    std::vector<double> t;
    t.reserve( count );
    auto const c0{ cpu_now() }; auto const y0{ cycles_now() };
    for ( std::uint32_t r{ 0 }; r < count; ++r )
    {
        pause_for( period_us );
        auto const t0{ clk::now() };
        shop.spread_the_sweat( iterations, [ & ]( iterations_t const b, iterations_t const e ) noexcept { for ( auto i{ b }; i < e; ++i ) spin_work( ns_per_iteration ); } );
        t.push_back( to_ns( clk::now() - t0 ) );
    }
    auto const c1{ cpu_now() }; auto const y1{ cycles_now() };
    auto const work_ns{ static_cast<double>( count ) * iterations * ns_per_iteration };
    // CPU time beyond the work itself (as long as the work takes on the
    // calling thread), the waiting caller's included.
    std::println( "paced [spreads={} iterations={} ns_per_iteration={:.0f} period_us={}] {} process_cpu_ms={:.2f} caller_cpu_ms={:.2f} work_ms={:.2f} overhead_cpu_us_per_spread={:.2f} process_mcycles_per_spread={:.3f}",
        count, iterations, ns_per_iteration, period_us, fmt( "ns", summarize( t ) ),
        ( c1.process - c0.process ) / 1e6, ( c1.thread - c0.thread ) / 1e6, work_ns / 1e6,
        ( ( c1.process - c0.process ) - work_ns ) / 1e3 / count,
        ( y1.process - y0.process ) / 1e6 / count );
}

template <typename Shop>
void paced_fire( Shop & shop, double const work_ns, std::uint32_t const period_us, std::uint32_t const count )
{
    std::vector<double> t;
    t.reserve( count );
    auto const c0{ cpu_now() }; auto const y0{ cycles_now() };
    for ( std::uint32_t r{ 0 }; r < count; ++r )
    {
        pause_for( period_us );
        std::atomic<std::int64_t> started{ 0 };
        std::atomic<bool        > done   { false };
        auto const t0{ clk::now() };
        shop.fire_and_forget( [ & ]() noexcept
        {
            started.store( clk::now().time_since_epoch().count(), std::memory_order_relaxed );
            spin_work( work_ns );
            done.store( true, std::memory_order_release );
        } );
        wait_until( [ & ] { return done.load( std::memory_order_acquire ); }, "a paced item did not run" );
        t.push_back( to_ns( clk::time_point{ clk::duration{ started.load( std::memory_order_relaxed ) } } - t0 ) );
    }
    auto const c1{ cpu_now() }; auto const y1{ cycles_now() };
    // The pool's CPU time beyond the item's work (the caller, which waits
    // by spinning, is left out).
    std::println( "paced_fire [items={} work_ns={:.0f} period_us={}] {} pool_overhead_cpu_us_per_item={:.2f} pool_mcycles_per_item={:.3f}",
        count, work_ns, period_us, fmt( "start_ns", summarize( t ) ),
        ( ( c1.process - c0.process ) - ( c1.thread - c0.thread ) - static_cast<double>( count ) * work_ns ) / 1e3 / count,
        ( ( y1.process - y0.process ) - ( y1.thread - y0.thread ) ) / 1e6 / count );
}

//------------------------------------------------------------------------------

std::vector<std::string> only;
bool selected( std::string_view const name ) { return only.empty() || std::find( only.begin(), only.end(), name ) != only.end(); }

template <typename Shop>
void run_all( Shop & shop )
{
    auto const p{ static_cast<iterations_t>( shop.number_of_workers() ) };
    if ( selected( "fire"         ) ) fire( shop, 200'000 );
    if ( selected( "fire_latency" ) ) { fire_latency( shop, 20, reps( 2000 ) ); fire_latency( shop, 3000, reps( 300 ) ); }
    if ( selected( "spread_noop"  ) ) { spread_noop( shop, p, reps( 20'000 ) ); spread_noop( shop, 1024, reps( 20'000 ) ); spread_noop( shop, 10'000'000, reps( 40 ) ); }
    if ( selected( "spread_work"  ) )
    {
        spread_work( shop, "W1", p   , 20'000, reps( 300 ) );
        spread_work( shop, "W2", 1024,  1'000, reps( 300 ) );
        spread_work( shop, "W3", 1000, 10'000, reps( 100 ) );
    }
    if ( selected( "nested"       ) ) { nested( shop, "N1", 2, p, 20'000, reps( 30 ) ); nested( shop, "N2", 3, 8, 5'000, reps( 100 ) ); }
    if ( selected( "concurrent"   ) ) { concurrent( shop, 4, p, 20'000, reps( 100 ) ); concurrent( shop, 12, p, 20'000, reps( 50 ) ); }
    if ( selected( "idle_cpu"     ) ) idle_cpu( "work" );
    if ( selected( "paced"        ) ) { paced_spreads( shop, p, 2'000, 2000, reps( 500 ) ); paced_fire( shop, 2'000, 1000, reps( 1000 ) ); }
    if ( selected( "saturated"    ) ) { saturated( shop, p, 100'000 ); saturated( shop, p, 600'000 ); }
    if ( selected( "idle_cpu"     ) ) idle_cpu( "saturated" );
}

//------------------------------------------------------------------------------
} // anonymous namespace
//------------------------------------------------------------------------------

int main( int const argc, char const * const argv[] )
{
    std::setvbuf( stdout, nullptr, _IONBF, 0 ); // a run killed at its timeout still shows how far it got
    std::string_view impl{ "generic" };
    std::string_view qos { "default" };
    unsigned         threads{ 0 };
    for ( int a{ 1 }; a < argc; ++a )
    {
        std::string_view const arg{ argv[ a ] };
        if      ( arg.starts_with( "--impl="       ) ) impl = arg.substr( 7 );
        else if ( arg.starts_with( "--qos="        ) ) qos = arg.substr( 6 );
        else if ( arg.starts_with( "--threads="    ) ) threads = static_cast<unsigned>( std::strtoul( std::string{ arg.substr( 10 ) }.c_str(), nullptr, 10 ) );
        else if ( arg.starts_with( "--reps-scale=" ) ) reps_scale = std::strtod( std::string{ arg.substr( 13 ) }.c_str(), nullptr );
#   if PSI_SWEATER_SPIN_BEFORE_SUSPENSION
        else if ( arg.starts_with( "--worker-spin=" ) ) psi::sweater::generic::shop::worker_spin_count = static_cast<std::uint32_t>( std::strtoul( std::string{ arg.substr( 14 ) }.c_str(), nullptr, 10 ) );
        else if ( arg.starts_with( "--caller-spin=" ) ) psi::sweater::generic::shop::caller_spin_count = static_cast<std::uint32_t>( std::strtoul( std::string{ arg.substr( 14 ) }.c_str(), nullptr, 10 ) );
#   endif
        else if ( arg.starts_with( "--only="       ) )
        {
            auto list{ arg.substr( 7 ) };
            while ( !list.empty() )
            {
                auto const comma{ list.find( ',' ) };
                only.emplace_back( list.substr( 0, comma ) );
                list = ( comma == list.npos ) ? std::string_view{} : list.substr( comma + 1 );
            }
        }
        else { std::println( stderr, "unknown argument {}", arg ); return 2; }
    }
#if defined( _WIN32 )
    // The process's power throttling (EcoQoS), for all of its threads: left
    // to Windows (default), explicitly off (high) or on (eco).
    if ( qos != "default" )
    {
        PROCESS_POWER_THROTTLING_STATE state{ .Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION, .ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED, .StateMask = ( qos == "eco" ) ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED : 0UL };
        if ( !::SetProcessInformation( ::GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof( state ) ) )
            fail( "SetProcessInformation( ProcessPowerThrottling ) failed" );
    }
#endif
    calibrate();
    std::println( "# sweater_platform_bench impl={} qos={} hardware_concurrency={} spin_iterations_per_ns={:.4f} cycles_per_ns={:.3f}", impl, qos, std::thread::hardware_concurrency(), spin_iterations_per_ns, cycles_per_ns );
#if PSI_SWEATER_SPIN_BEFORE_SUSPENSION
    if ( impl == "generic" )
        std::println( "# worker_spin_count={} caller_spin_count={}", psi::sweater::generic::shop::worker_spin_count, psi::sweater::generic::shop::caller_spin_count );
#endif
    if ( impl == "generic" )
    {
        psi::sweater::generic::shop shop;
        if ( threads )
            shop.set_max_allowed_threads( static_cast<psi::sweater::generic::hardware_concurrency_t>( threads ) );
        std::println( "# workers={}", shop.number_of_workers() );
        run_all( shop );
        idle_cpu( "end" );
    }
#if defined( _WIN32 ) || defined( __APPLE__ )
    else if ( impl == "native" )
    {
#   if defined( _WIN32 )
        psi::sweater::windows::shop shop;
#   else
        psi::sweater::apple::shop shop;
#   endif
        std::println( "# workers={}", shop.number_of_workers() );
        run_all( shop );
        idle_cpu( "end" );
    }
#endif
    else { std::println( stderr, "no impl {}", impl ); return 2; }
    std::fflush( stdout );
    return 0;
}
