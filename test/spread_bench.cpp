////////////////////////////////////////////////////////////////////////////////
/// spread_the_sweat benchmark harness (generic shop).
///
/// One harness for comparing implementations of the generic pool's spread
/// (parallel loop) machinery. It builds against every revision of the library
/// since the pool gained spread_the_sweat()/fire_and_forget()/number_of_items(),
/// so the same scenarios can be run on a base revision and on a candidate.
///
/// Scenarios (select with --only=a,b,...; all run by default):
///   fire          control: N no-op fire_and_forget items (submit and completion
///                 cost per item) and the fire-to-start latency of single items
///                 fired into an idle pool.
///   small         many small no-op spreads (as many iterations as there are
///                 participants, and 1024), each one timed.
///   large         few large no-op spreads (10M iterations): the cost of handing
///                 out the iterations.
///   nested        nested spreads of depth 2, 3 and 4 (about 4096 leaves each),
///                 every leaf counted so that a lost or repeated iteration is an
///                 ERROR line.
///   after_spreads bursts of small spreads on an idle pool, then one fired item:
///                 the queue entries a spread leaves behind (invites that
///                 nobody took before the caller finished) show up as the
///                 latency of that item and as the peak of number_of_items();
///                 the time of the burst, and from its start to the start of
///                 the fired item, show what the burst itself cost.
///   busy          every participant is held by a spread whose chunks block; one
///                 (and then four concurrent) external threads spread meanwhile.
///                 Reports the spread latency while held, the peak number of
///                 stale entries, and the latency/completion of work fired
///                 right after the hold ends. The hold is released at a time
///                 cap, so a revision whose spread waits for busy workers
///                 finishes too (its latency then shows the cap).
///   locality      repeated spreads over the same array (from the L2 size to 8x
///                 the last-level cache) with real per-element work: ns per
///                 element, speedup over one thread, and the fraction of pages
///                 that the same thread processed in two consecutive passes.
///   work          W1: as many iterations as participants, 20 us each; W2: 1024
///                 iterations of 1 us: spreads of real work.
///   ramp          W3: one spread of 50 us, 200 us, 1 ms and 10 ms in all, as
///                 many iterations as participants: how fast workers arrive.
///                 The work and ramp rows run twice, on a pool whose workers
///                 still spin after the previous repetition (pool=spinning: a
///                 loop that spreads again and again) and on one whose workers
///                 have gone to sleep (pool=sleeping, --settle-us before each
///                 repetition: how fast workers arrive at a sleeping pool).
///   nested_work   N4: depth 2, fan-out = participants, 20 us leaves; N5: depth
///                 3, fan-out 8, 100 us leaves; N6: an outer spread of 4, each
///                 an inner one of 256 x 20 us (the outer one narrower than the
///                 pool: the inner ones must use the rest).
///   after_short   B2: a 10 us spread, then at once a 10 ms one: what an earlier
///                 spread leaves behind must not cost the next one its workers.
///                 Each repetition starts on a sleeping pool (--settle-us), so
///                 that the row does not depend on the scenario run before it.
///   freed         B3: every thread of the pool held for 5 ms while a 100 ms
///                 spread starts: workers that become free must join it.
///   fire_busy     F4: fired items while 1 and 4 other threads spread W1.
///   concurrent    C1-C3: 4, 12 and 80 outside threads spreading W1 at once:
///                 the time of each spread, the spreads completed per ms by
///                 all callers together, and the threads that ran each one;
///                 the CPU time of the process per spread, how long the callers
///                 waited for the workers after their own last chunk (mean,
///                 and per 1000 spreads how often for more than 50 us, where
///                 the shop's events can be overridden), and how long a caller
///                 was off its core: the spreads that ran alone, and the share
///                 of the time of the slowest 1% of the spreads (Windows: 0).
///                 The spreads per ms of all callers fix the mean time of a
///                 spread (callers / throughput): a median below that mean
///                 means that the spreads were shared unevenly.
///   wakes         F5: per fired item (serial and burst) and per small spread,
///                 the items the workers ran and how often a worker came back
///                 from waiting for work (mostly without having slept), where
///                 the shop's events can be overridden (weak symbols: not on
///                 Windows); and, in a build with PSI_SWEATER_SEMA_STATS, how
///                 often a thread went to sleep on a semaphore and how often a
///                 signal had to wake one (a system call each).
///   locsweep      passes over one array at eighths of the last-level cache (or
///                 --loc-mb=a,b,...) with three kernels (--kernels=): chain (the
///                 locality work), stream (one multiply-add per float: memory
///                 bandwidth) and gather (a dependent random read per line:
///                 memory latency), with who took part and the caller's wait.
///   uneven        spreads of 4096 iterations whose costs differ (flat, rising,
///                 falling, random spikes, a heavy tail), the total fixed.
///   nested_widths nests whose levels differ in width (2 x 256, pool x 4, 8 x
///                 1..128, 3 x 5 x 7, a binary tree of depth 8).
/// Every scenario also reports heap allocations (operator new calls, counted by
/// the replacement operators below) per spread or per fired item. Every spread
/// row with work in it reports its participants (threads that ran at least one
/// iteration: mean, p10, min) and when the 2nd, the half-th and the last of
/// them ran their first iteration (ns after the call, p50/p99/max), and, where
/// the shop's events can be overridden, how long the caller waited for its
/// workers after its own last chunk (caller_join_ns).
/// Work is spin_work() calibrated at start-up to the stated ns per iteration.
/// The speedup columns divide that nominal one-thread time of the work by the
/// measured time. The work is a dependent multiply chain, which both hardware
/// threads of a core run at nearly full speed, so it scales with the hardware
/// threads, not the cores: compare it between revisions, not to a core count.
///
/// Output: one line per result, `scenario [params] key=value ...`, so that two
/// runs can be diffed or grepped. The header line names the git revision and
/// the spread mechanism the library was detected (by CMake) to have.
///
/// Build (the target is EXCLUDE_FROM_ALL; Release/LTO as for any timing):
///   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
///   cmake --build build --target sweater_spread_bench
///   build/test/sweater_spread_bench [--quick] [--only=small,busy] [--threads=N]
///                                   [--max-mb=1024] [--reps-scale=F]
///   --quick        a tenth of the repetitions (a smoke run, not a measurement)
///   --threads=N    shop::set_max_allowed_threads( N ) before the run
///   --max-mb=M     the largest locality array (default 1024 MiB)
///   --reps-scale=F multiplies every repetition count
///   --seed=S       the order of the scenarios (shuffled; printed in the header)
///   --background-load=N  N threads spinning at the default priority (also in a
///                  run started under SCHED_FIFO) for the whole run: the
///                  variant in which preemption shows (run the other variant
///                  under SCHED_FIFO, e.g. chrt -f 50)
///   --settle-us=N  how long the rows with a sleeping pool wait before each
///                  repetition so that the workers go to sleep (default 3000)
///   --caller-spin=N  shop::caller_spin_count before the run (where the
///                  revision has it): how long a caller that is not a worker
///                  spins for the workers
/// For an A/B: build both revisions with the same compiler and flags (copy this
/// file and its block in test/CMakeLists.txt onto each), run them alternately on
/// the same quiet machine, compare medians (p50) first, and count a difference
/// only where the ranges over the rounds do not overlap; the p99 and max
/// columns of the busy and after_spreads scenarios are where queue entries
/// left behind by a spread show up. Use at least 10 rounds, rotate the order of
/// the revisions and give every revision of a round the same --seed.
/// Measure both with SCHED_FIFO and with --background-load: a SCHED_FIFO thread
/// is never preempted, so only the background load shows what a caller loses
/// when a thread that holds a chunk of its spread is taken off its core.
/// Under SCHED_FIFO with more spinning threads than cores, the thread that runs
/// the harness itself can wait for a core behind spreading threads that never
/// sleep (fire_busy, whose spreaders only yield between spreads), so a run can
/// take many times its usual length, and its figures then include that wait.
///
/// Not counted: the moodycamel queue's block allocations go through
/// boost::alignment::aligned_alloc, not operator new (they are amortized: a
/// block holds many items and is reused).
////////////////////////////////////////////////////////////////////////////////
#include <psi/sweater/impls/generic.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <memory>
#include <new>
#include <print>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if defined( _WIN32 )
#   include <windows.h>
#   include <malloc.h>
#elif defined( __APPLE__ )
#   include <pthread.h>
#   include <sched.h>
#   include <sys/resource.h>
#   include <sys/sysctl.h>
#   include <unistd.h>
#else
#   include <pthread.h>
#   include <sched.h>
#   include <sys/resource.h>
#   include <unistd.h>
#endif

#ifndef SWEATER_BENCH_REVISION
#   define SWEATER_BENCH_REVISION "unknown"
#endif
// Set by test/CMakeLists.txt from the library sources (older revisions lack
// them): 0 = a spread queues its chunks on workers and waits on a barrier,
// 1 = like 0 while workers are free; a spread from a busy pool shares its
// iterations through a heap object and queues pointer-only invites,
// 2 = every spread's iterations are claimed chunk by chunk that way,
// 3 = the state is on the caller's stack, invites name its slot,
// 4 = one queue entry per spread, put back while it can use workers,
// 5 = workers look for spreads on a board of the active ones,
// 6 = state on the caller's stack, one ticket per slot, invites for idle workers,
// 7 = 6, and a nested spread leaves the sleepers to the enclosing spread.
#ifndef SWEATER_BENCH_SPREAD_MECHANISM
#   define SWEATER_BENCH_SPREAD_MECHANISM 0
#endif
// Set by test/CMakeLists.txt where the library can report its semaphores'
// counts so far (only a build with PSI_SWEATER_SEMA_STATS counts).
#if defined( SWEATER_BENCH_SEMAPHORE_STATS ) && defined( PSI_SWEATER_SEMA_STATS )
#   define SWEATER_BENCH_SLEEPS 1
#else
#   define SWEATER_BENCH_SLEEPS 0
#endif
#if defined( __GNUC__ )
#   define SWEATER_BENCH_EVENTS 1
#else
#   define SWEATER_BENCH_EVENTS 0
#endif
namespace { constexpr bool defined_events{ SWEATER_BENCH_EVENTS }; }

//------------------------------------------------------------------------------
// Allocation counter: every global operator new form is replaced (so the count
// covers the library's own `new ( std::nothrow )` too).
//------------------------------------------------------------------------------
namespace
{
    constinit std::atomic<std::uint64_t> g_allocations  { 0 };
    constinit std::atomic<std::uint64_t> g_deallocations{ 0 };

    void * counted_alloc( std::size_t const size, std::size_t const align = alignof( std::max_align_t ) ) noexcept
    {
        g_allocations.fetch_add( 1, std::memory_order_relaxed );
        auto const sz{ size ? size : 1 };
#   if defined( _WIN32 )
        return _aligned_malloc( sz, align );
#   else
        if ( align <= alignof( std::max_align_t ) )
            return std::malloc( sz );
        void * p{ nullptr };
        return ::posix_memalign( &p, align, sz ) == 0 ? p : nullptr;
#   endif
    }
    void counted_free( void * const p ) noexcept
    {
        if ( !p ) return;
        g_deallocations.fetch_add( 1, std::memory_order_relaxed );
#   if defined( _WIN32 )
        _aligned_free( p );
#   else
        std::free( p );
#   endif
    }
    void * counted_alloc_or_throw( std::size_t const size, std::size_t const align = alignof( std::max_align_t ) )
    {
        if ( auto const p{ counted_alloc( size, align ) } ) return p;
        throw std::bad_alloc{};
    }

    std::uint64_t allocations() noexcept { return g_allocations.load( std::memory_order_relaxed ); }
} // anonymous namespace

void * operator new  ( std::size_t const s                                            ) { return counted_alloc_or_throw( s ); }
void * operator new[]( std::size_t const s                                            ) { return counted_alloc_or_throw( s ); }
void * operator new  ( std::size_t const s, std::nothrow_t const &                    ) noexcept { return counted_alloc( s ); }
void * operator new[]( std::size_t const s, std::nothrow_t const &                    ) noexcept { return counted_alloc( s ); }
void * operator new  ( std::size_t const s, std::align_val_t const a                  ) { return counted_alloc_or_throw( s, static_cast<std::size_t>( a ) ); }
void * operator new[]( std::size_t const s, std::align_val_t const a                  ) { return counted_alloc_or_throw( s, static_cast<std::size_t>( a ) ); }
void * operator new  ( std::size_t const s, std::align_val_t const a, std::nothrow_t const & ) noexcept { return counted_alloc( s, static_cast<std::size_t>( a ) ); }
void * operator new[]( std::size_t const s, std::align_val_t const a, std::nothrow_t const & ) noexcept { return counted_alloc( s, static_cast<std::size_t>( a ) ); }
void operator delete  ( void * const p                                                ) noexcept { counted_free( p ); }
void operator delete[]( void * const p                                                ) noexcept { counted_free( p ); }
void operator delete  ( void * const p, std::size_t                                   ) noexcept { counted_free( p ); }
void operator delete[]( void * const p, std::size_t                                   ) noexcept { counted_free( p ); }
void operator delete  ( void * const p, std::nothrow_t const &                        ) noexcept { counted_free( p ); }
void operator delete[]( void * const p, std::nothrow_t const &                        ) noexcept { counted_free( p ); }
void operator delete  ( void * const p, std::align_val_t                              ) noexcept { counted_free( p ); }
void operator delete[]( void * const p, std::align_val_t                              ) noexcept { counted_free( p ); }
void operator delete  ( void * const p, std::size_t, std::align_val_t                 ) noexcept { counted_free( p ); }
void operator delete[]( void * const p, std::size_t, std::align_val_t                 ) noexcept { counted_free( p ); }
void operator delete  ( void * const p, std::align_val_t, std::nothrow_t const &      ) noexcept { counted_free( p ); }
void operator delete[]( void * const p, std::align_val_t, std::nothrow_t const &      ) noexcept { counted_free( p ); }

//------------------------------------------------------------------------------
// The shop's events, counted where they are weak symbols (see generic.cpp). A
// revision that lacks one of them simply never calls the definition here.
//------------------------------------------------------------------------------
namespace
{
    struct shop_events
    {
        bool                       available;
        std::atomic<std::uint64_t> worker_wakes        { 0 };
        std::atomic<std::uint64_t> worker_items        { 0 };
        std::atomic<std::uint64_t> spreads_without_slot{ 0 };
        std::atomic<bool>          time_joins          { false };
        std::atomic<bool>          sum_joins           { false }; // concurrent rows: every caller's joins, summed
        std::atomic<std::uint64_t> join_sum_ns         { 0 };
        std::atomic<std::uint64_t> join_count          { 0 };
        std::atomic<std::uint64_t> join_long           { 0 }; // joins over 50 us
        std::vector<double>        join_ns{}; // written by the one thread whose joins are timed
    }; // struct shop_events
    shop_events events_seen{ .available = defined_events };
    [[ maybe_unused ]] thread_local std::chrono::steady_clock::time_point join_started; // only the event hooks use it
} // anonymous namespace

#if SWEATER_BENCH_EVENTS
namespace psi::sweater::generic::events
{
    void worker_sleep_end   ( hardware_concurrency_t ) noexcept;
    void worker_work_begin  ( hardware_concurrency_t ) noexcept;
    void spread_without_slot( std::uint32_t          ) noexcept;
    void caller_join_begin  ( bool                   ) noexcept;
    void caller_join_end    (                        ) noexcept;

    void worker_sleep_end   ( hardware_concurrency_t ) noexcept { events_seen.worker_wakes        .fetch_add( 1, std::memory_order_relaxed ); }
    void worker_work_begin  ( hardware_concurrency_t ) noexcept { events_seen.worker_items        .fetch_add( 1, std::memory_order_relaxed ); }
    void spread_without_slot( std::uint32_t          ) noexcept { events_seen.spreads_without_slot.fetch_add( 1, std::memory_order_relaxed ); }
    void caller_join_begin  ( bool                   ) noexcept { if ( events_seen.time_joins.load( std::memory_order_relaxed ) || events_seen.sum_joins.load( std::memory_order_relaxed ) ) join_started = std::chrono::steady_clock::now(); }
    void caller_join_end    (                        ) noexcept
    {
        if ( events_seen.time_joins.load( std::memory_order_relaxed ) ) events_seen.join_ns.push_back( std::chrono::duration<double, std::nano>( std::chrono::steady_clock::now() - join_started ).count() );
        else if ( events_seen.sum_joins.load( std::memory_order_relaxed ) )
        {
            auto const ns{ static_cast<std::uint64_t>( std::chrono::duration_cast<std::chrono::nanoseconds>( std::chrono::steady_clock::now() - join_started ).count() ) };
            events_seen.join_sum_ns.fetch_add( ns, std::memory_order_relaxed );
            events_seen.join_count .fetch_add( 1 , std::memory_order_relaxed );
            if ( ns > 50'000 ) events_seen.join_long.fetch_add( 1, std::memory_order_relaxed );
        }
    }
} // namespace psi::sweater::generic::events
#endif // SWEATER_BENCH_EVENTS

//------------------------------------------------------------------------------
namespace
{
    using shop_t       = psi::sweater::generic::shop;
    using iterations_t = shop_t::iterations_t;
    using clk          = std::chrono::steady_clock;

    struct options
    {
        bool        quick     { false };
        double      reps_scale{ 1.0 };
        unsigned    threads   { 0 };
        std::size_t max_mb    { 1024 };
        std::string only;
        std::uint64_t seed      { 0 };
        unsigned    background{ 0 };
        unsigned    settle_us { 3000 };
        long        caller_spin{ -1 };
        std::string loc_mb;  // locsweep: sizes in MiB (default: eighths of the last-level cache)
        std::string kernels; // locsweep: a subset of chain,stream,gather

        bool wants( std::string_view const name ) const
        {
            if ( only.empty() ) return true;
            std::string_view rest{ only };
            while ( !rest.empty() )
            {
                auto const comma{ rest.find( ',' ) };
                if ( rest.substr( 0, comma ) == name ) return true;
                if ( comma == std::string_view::npos ) break;
                rest.remove_prefix( comma + 1 );
            }
            return false;
        }
        std::uint32_t reps( std::uint32_t const n ) const
        {
            auto const scaled{ static_cast<double>( n ) * reps_scale / ( quick ? 10.0 : 1.0 ) };
            return std::max<std::uint32_t>( 1, static_cast<std::uint32_t>( scaled ) );
        }
    }; // struct options

    double to_ns( clk::duration const d ) noexcept { return std::chrono::duration<double, std::nano>( d ).count(); }

    struct summary { double p50, p90, p99, max, mean; };
    summary summarize( std::vector<double> v )
    {
        if ( v.empty() ) return {};
        std::ranges::sort( v );
        auto const at{ [&]( double const q ) { return v[ std::min( v.size() - 1, static_cast<std::size_t>( q * static_cast<double>( v.size() ) ) ) ]; } };
        double sum{ 0 };
        for ( auto const x : v ) sum += x;
        return { at( 0.50 ), at( 0.90 ), at( 0.99 ), v.back(), sum / static_cast<double>( v.size() ) };
    }
    std::string fmt_summary( std::string_view const prefix, summary const s )
    {
        return std::format( "{0}_p50={1:.0f} {0}_p90={2:.0f} {0}_p99={3:.0f} {0}_max={4:.0f} {0}_mean={5:.0f}", prefix, s.p50, s.p90, s.p99, s.max, s.mean );
    }

    // Busy-waits (yielding) until pred() or the deadline; returns pred().
    template <typename Pred>
    bool wait_until( Pred const & pred, clk::duration const limit )
    {
        auto const deadline{ clk::now() + limit };
        while ( !pred() )
        {
            if ( clk::now() > deadline ) return pred();
            std::this_thread::yield();
        }
        return true;
    }

    // number_of_items() as a signed count: on some revisions the counter is
    // briefly decremented before it is incremented (a hardware_concurrency_t
    // that wraps), so read it as signed and clamp at zero.
    std::uint32_t items( shop_t const & shop ) noexcept
    {
        using count_t = decltype( shop.number_of_items() );
        auto const n{ static_cast<std::make_signed_t<count_t>>( shop.number_of_items() ) };
        return n > 0 ? static_cast<std::uint32_t>( n ) : 0;
    }

    // Waits for the shop to report no items (stale invites discarded,
    // fired items done); returns how long it took, or a negative value on timeout.
    double drain_ns( shop_t const & shop, clk::duration const limit = std::chrono::seconds{ 2 } )
    {
        auto const t0{ clk::now() };
        if ( !wait_until( [&] { return items( shop ) == 0; }, limit ) ) return -1;
        return to_ns( clk::now() - t0 );
    }

    void escape( void const * const p ) noexcept
    {
#   if defined( __GNUC__ ) || defined( __clang__ )
        asm volatile( "" : : "g"( p ) : "memory" );
#   else
        static void const * volatile sink; sink = p;
#   endif
    }

    // A dependent chain of a few dozen ns: work that is not free but does not
    // touch memory.
    BOOST_NOINLINE
    void spin_work( std::uint32_t const rounds ) noexcept
    {
        std::uint64_t x{ rounds };
        for ( std::uint32_t i{ 0 }; i < rounds; ++i ) { x = x * 6364136223846793005ULL + 1442695040888963407ULL; }
        escape( &x );
    }

    //--------------------------------------------------------------------------
    // fire: control
    //--------------------------------------------------------------------------
    void bench_fire( shop_t & shop, options const & opt )
    {
        auto const n{ opt.reps( 200'000 ) };
        std::atomic<std::uint32_t> done{ 0 };
        auto const work{ [&done]() noexcept { done.fetch_add( 1, std::memory_order_relaxed ); } };
        auto const fire{ [&] { while ( !shop.fire_and_forget( work ) ) std::this_thread::yield(); } };

        for ( std::uint32_t i{ 0 }; i < n / 10; ++i ) fire(); // warmup
        wait_until( [&] { return done.load( std::memory_order_acquire ) == n / 10; }, std::chrono::seconds{ 10 } );
        done.store( 0, std::memory_order_relaxed );

        auto const a0{ allocations() };
        auto const t0{ clk::now() };
        for ( std::uint32_t i{ 0 }; i < n; ++i ) fire();
        auto const t_submitted{ clk::now() };
        wait_until( [&] { return done.load( std::memory_order_acquire ) == n; }, std::chrono::seconds{ 30 } );
        auto const t_done{ clk::now() };
        auto const a1{ allocations() };
        std::println( "fire [n={}] submit_ns_per_item={:.1f} completion_ns_per_item={:.1f} allocs_per_item={:.3f}",
            n, to_ns( t_submitted - t0 ) / n, to_ns( t_done - t0 ) / n, static_cast<double>( a1 - a0 ) / n );

        // Fire-to-start latency of single items into an otherwise idle pool.
        auto const rounds{ opt.reps( 5'000 ) };
        std::vector<double> latency; latency.reserve( rounds );
        std::atomic<std::int64_t> started_at{ 0 };
        for ( std::uint32_t r{ 0 }; r < rounds; ++r )
        {
            started_at.store( 0, std::memory_order_relaxed );
            auto const t_fire{ clk::now() };
            while ( !shop.fire_and_forget( [&started_at]() noexcept { started_at.store( clk::now().time_since_epoch().count(), std::memory_order_release ); } ) ) std::this_thread::yield();
            wait_until( [&] { return started_at.load( std::memory_order_acquire ) != 0; }, std::chrono::seconds{ 2 } );
            latency.push_back( to_ns( clk::duration{ started_at.load( std::memory_order_relaxed ) } - t_fire.time_since_epoch() ) );
        }
        std::println( "fire_latency [rounds={}] {}", rounds, fmt_summary( "ns", summarize( std::move( latency ) ) ) );
    }

    //--------------------------------------------------------------------------
    // small / large no-op spreads
    //--------------------------------------------------------------------------
    void bench_spread_noop( shop_t & shop, char const * const scenario, iterations_t const iterations, std::uint32_t const spreads )
    {
        auto const work{ []( iterations_t, iterations_t ) noexcept {} };
        for ( std::uint32_t i{ 0 }; i < std::max<std::uint32_t>( 1, spreads / 10 ); ++i ) shop.spread_the_sweat( iterations, work ); // warmup

        std::vector<double> t; t.reserve( spreads );
        auto const a0{ allocations() };
        for ( std::uint32_t i{ 0 }; i < spreads; ++i )
        {
            auto const t0{ clk::now() };
            shop.spread_the_sweat( iterations, work );
            t.push_back( to_ns( clk::now() - t0 ) );
        }
        auto const a1{ allocations() };
        auto const stale{ items( shop ) };
        std::println( "{} [iterations={} spreads={}] {} allocs_per_spread={:.3f} items_left={} drain_ns={:.0f}",
            scenario, iterations, spreads, fmt_summary( "ns", summarize( std::move( t ) ) ),
            static_cast<double>( a1 - a0 ) / spreads, stale, drain_ns( shop ) );
    }

    //--------------------------------------------------------------------------
    // nested spreads
    //--------------------------------------------------------------------------
    struct nest
    {
        // A counter per thread (one cache line each): an add to one shared
        // counter costs more than a 35 ns leaf as soon as a few threads run
        // leaves at once, and the row would time that counter instead of the
        // spreads. A chunk can be a single leaf, so counting per chunk does
        // not help.
        struct alignas( 64 ) leaf_count { std::atomic<std::uint64_t> n{ 0 }; };
        static constexpr unsigned counters{ 256 };

        shop_t                        & shop;
        unsigned                        fanout;
        std::unique_ptr<leaf_count[]>   leaf_counts{ std::make_unique<leaf_count[]>( counters ) };
        // Every spread adds one: apart from the members above, which every
        // chunk reads.
        alignas( 64 ) std::atomic<std::uint64_t> spreads{ 0 };

        static unsigned counter_of_this_thread() noexcept
        {
            static constinit std::atomic<unsigned> next{ 0 };
            thread_local unsigned const mine{ next.fetch_add( 1, std::memory_order_relaxed ) % counters };
            return mine;
        }

        // The leaves run since the last call (not while a spread runs).
        std::uint64_t take_leaves() noexcept
        {
            std::uint64_t sum{ 0 };
            for ( unsigned i{ 0 }; i < counters; ++i ) sum += leaf_counts[ i ].n.exchange( 0, std::memory_order_relaxed );
            return sum;
        }

        void level( unsigned const remaining ) noexcept
        {
            spreads.fetch_add( 1, std::memory_order_relaxed );
            shop.spread_the_sweat( fanout, [this, remaining]( iterations_t const b, iterations_t const e ) noexcept
            {
                if ( remaining == 1 )
                {
                    for ( auto i{ b }; i < e; ++i ) spin_work( 32 );
                    leaf_counts[ counter_of_this_thread() ].n.fetch_add( e - b, std::memory_order_relaxed );
                }
                else
                {
                    for ( auto i{ b }; i < e; ++i ) level( remaining - 1 );
                }
            } );
        }
    }; // struct nest

    void bench_nested( shop_t & shop, options const & opt )
    {
        struct { unsigned depth, fanout; std::uint32_t reps; } const cases[]{ { 2, 64, 2'000 }, { 3, 16, 1'000 }, { 4, 8, 1'000 } };
        for ( auto const c : cases )
        {
            auto const reps{ opt.reps( c.reps ) };
            std::uint64_t expected{ 1 };
            for ( unsigned d{ 0 }; d < c.depth; ++d ) expected *= c.fanout;

            nest n{ shop, c.fanout };
            for ( std::uint32_t i{ 0 }; i < std::max<std::uint32_t>( 1, reps / 10 ); ++i ) n.level( c.depth ); // warmup
            std::vector<double> t; t.reserve( reps );
            std::uint32_t errors{ 0 };
            n.spreads.store( 0, std::memory_order_relaxed );
            auto const a0{ allocations() };
            n.take_leaves();
            for ( std::uint32_t r{ 0 }; r < reps; ++r )
            {
                auto const t0{ clk::now() };
                n.level( c.depth );
                t.push_back( to_ns( clk::now() - t0 ) );
                if ( n.take_leaves() != expected ) ++errors;
            }
            auto const a1{ allocations() };
            auto const total_spreads{ n.spreads.load( std::memory_order_relaxed ) };
            if ( errors )
                std::println( "ERROR nested [depth={}] {} of {} top-level spreads did not run every leaf exactly once", c.depth, errors, reps );
            std::println( "nested [depth={} fanout={} leaves={} reps={}] {} spreads_per_rep={} allocs_per_spread={:.3f} items_left={} drain_ns={:.0f}",
                c.depth, c.fanout, expected, reps, fmt_summary( "ns", summarize( std::move( t ) ) ),
                total_spreads / reps, static_cast<double>( a1 - a0 ) / static_cast<double>( total_spreads ),
                items( shop ), drain_ns( shop ) );
        }
    }

    //--------------------------------------------------------------------------
    // after_spreads: what a burst of small spreads leaves for the next fired item
    //--------------------------------------------------------------------------
    void bench_after_spreads( shop_t & shop, options const & opt )
    {
        auto const participants{ static_cast<iterations_t>( shop.number_of_workers() ) };
        auto const rounds{ opt.reps( 5'000 ) };
        auto const work{ []( iterations_t const b, iterations_t const e ) noexcept { for ( auto i{ b }; i < e; ++i ) spin_work( 16 ); } };
        std::atomic<std::int64_t> started_at{ 0 };
        auto const probe{ [&started_at]() noexcept { started_at.store( clk::now().time_since_epoch().count(), std::memory_order_release ); } };

        for ( std::uint32_t burst : { 0U, 1U, 8U } ) // 0 = the control: the same rounds without spreads
        {
            std::vector<double> latency, burst_ns, burst_and_fire_ns; latency.reserve( rounds ); burst_ns.reserve( rounds ); burst_and_fire_ns.reserve( rounds );
            std::uint32_t peak_stale{ 0 };
            std::uint64_t sum_stale{ 0 };
            for ( std::uint32_t r{ 0 }; r < rounds; ++r )
            {
                auto const t_burst{ clk::now() };
                for ( std::uint32_t s{ 0 }; s < burst; ++s ) shop.spread_the_sweat( participants, work );
                burst_ns.push_back( to_ns( clk::now() - t_burst ) );
                auto const stale{ items( shop ) };
                peak_stale = std::max( peak_stale, stale );
                sum_stale += stale;
                started_at.store( 0, std::memory_order_relaxed );
                auto const t_fire{ clk::now() };
                while ( !shop.fire_and_forget( probe ) ) std::this_thread::yield();
                wait_until( [&] { return started_at.load( std::memory_order_acquire ) != 0; }, std::chrono::seconds{ 2 } );
                latency          .push_back( to_ns( clk::duration{ started_at.load( std::memory_order_relaxed ) } - t_fire .time_since_epoch() ) );
                burst_and_fire_ns.push_back( to_ns( clk::duration{ started_at.load( std::memory_order_relaxed ) } - t_burst.time_since_epoch() ) );
                wait_until( [&] { return items( shop ) == 0; }, std::chrono::milliseconds{ 100 } );
            }
            // The latency of the fired item alone favours a revision whose
            // spreads return later: their workers have had more time to take
            // what the spreads left queued. The burst and the time from its
            // start to the fired item's start show the whole.
            std::println( "after_spreads [burst={} iterations={} rounds={}] fire_{} stale_peak={} stale_mean={:.2f} burst_{} burst_and_fire_{}",
                burst, participants, rounds, fmt_summary( "ns", summarize( std::move( latency ) ) ), peak_stale,
                static_cast<double>( sum_stale ) / rounds, fmt_summary( "ns", summarize( std::move( burst_ns ) ) ), fmt_summary( "ns", summarize( std::move( burst_and_fire_ns ) ) ) );
        }
    }

    //--------------------------------------------------------------------------
    // busy: spreads while every participant is held, and what they leave behind
    //--------------------------------------------------------------------------
    void bench_busy( shop_t & shop, options const & opt )
    {
        auto const participants{ static_cast<iterations_t>( shop.number_of_workers() ) };
        auto const rounds      { opt.reps( 40 ) };
        auto const spreads     { opt.reps( 2'000 ) };
        auto const hold_cap    { std::chrono::milliseconds{ 250 } };
        auto const work        { []( iterations_t const b, iterations_t const e ) noexcept { for ( auto i{ b }; i < e; ++i ) spin_work( 16 ); } };

        for ( unsigned const spreaders : { 1U, 4U } )
        {
            std::vector<double> spread_ns, first_fire_ns, batch_ns, drain;
            std::uint32_t peak_stale{ 0 }, peak_stale_at_release{ 0 }, short_holds{ 0 }, capped{ 0 };
            std::uint64_t spreads_done{ 0 }, allocs{ 0 };

            for ( std::uint32_t r{ 0 }; r < rounds; ++r )
            {
                std::atomic<bool    > release{ false };
                std::atomic<unsigned> started{ 0 };
                std::thread holder{ [&]
                {
                    shop.spread_the_sweat( participants, [&]( iterations_t, iterations_t ) noexcept
                    {
                        started.fetch_add( 1, std::memory_order_release );
                        // Yields rather than sleeps: a sleep's timer granularity (about 15 ms
                        // on Windows) would end the hold late and swamp the latency measured
                        // right after it.
                        while ( !release.load( std::memory_order_acquire ) ) std::this_thread::yield();
                    } );
                } };
                if ( !wait_until( [&] { return started.load( std::memory_order_acquire ) == participants; }, std::chrono::milliseconds{ 500 } ) )
                    ++short_holds; // the mechanism did not give every chunk its own thread: measured with what it got
                auto const baseline{ items( shop ) };

                // The cap: a revision whose spread waits for a busy worker would otherwise wait forever.
                std::atomic<bool> spreaders_done{ false };
                std::thread watchdog{ [&]
                {
                    if ( !wait_until( [&] { return spreaders_done.load( std::memory_order_acquire ); }, hold_cap ) ) { release.store( true, std::memory_order_release ); }
                } };

                std::atomic<std::uint32_t> sampled_peak{ baseline };
                std::atomic<bool> sampling{ true };
                std::thread sampler{ [&]
                {
                    while ( sampling.load( std::memory_order_relaxed ) )
                    {
                        auto const now{ items( shop ) };
                        if ( now > sampled_peak.load( std::memory_order_relaxed ) ) sampled_peak.store( now, std::memory_order_relaxed );
                        std::this_thread::yield();
                    }
                } };

                std::vector<std::vector<double>> per_thread( spreaders );
                for ( auto & t : per_thread ) t.reserve( spreads );
                std::atomic<std::uint64_t> round_spreads{ 0 };
                std::atomic<unsigned> ready{ 0 };
                std::atomic<bool    > go   { false };
                std::uint64_t a0;
                {
                    // Started and waiting first: the allocation window covers
                    // only the spreads.
                    std::vector<std::thread> threads;
                    threads.reserve( spreaders );
                    for ( unsigned s{ 0 }; s < spreaders; ++s )
                        threads.emplace_back( [&, s]
                        {
                            auto & t{ per_thread[ s ] };
                            ready.fetch_add( 1, std::memory_order_release );
                            while ( !go.load( std::memory_order_acquire ) ) std::this_thread::yield();
                            for ( std::uint32_t i{ 0 }; i < spreads && !release.load( std::memory_order_relaxed ); ++i )
                            {
                                auto const t0{ clk::now() };
                                shop.spread_the_sweat( 1024, work );
                                t.push_back( to_ns( clk::now() - t0 ) );
                                round_spreads.fetch_add( 1, std::memory_order_relaxed );
                            }
                        } );
                    while ( ready.load( std::memory_order_acquire ) != spreaders ) std::this_thread::yield();
                    a0 = allocations();
                    go.store( true, std::memory_order_release );
                    for ( auto & t : threads ) t.join();
                }
                allocs += allocations() - a0;
                spreads_done += round_spreads.load( std::memory_order_relaxed );
                if ( release.load( std::memory_order_acquire ) ) ++capped;
                auto const at_release{ items( shop ) };

                // End the hold and fire right away: the first item, then a batch.
                spreaders_done.store( true, std::memory_order_release );
                std::atomic<std::int64_t> started_at{ 0 };
                std::atomic<std::uint32_t> batch_done{ 0 };
                auto const batch{ 4 * participants };
                release.store( true, std::memory_order_release );
                auto const t_fire{ clk::now() };
                while ( !shop.fire_and_forget( [&started_at]() noexcept { started_at.store( clk::now().time_since_epoch().count(), std::memory_order_release ); } ) ) std::this_thread::yield();
                for ( std::uint32_t i{ 0 }; i < batch; ++i )
                    while ( !shop.fire_and_forget( [&batch_done]() noexcept { spin_work( 64 ); batch_done.fetch_add( 1, std::memory_order_release ); } ) ) std::this_thread::yield();
                wait_until( [&] { return started_at.load( std::memory_order_acquire ) != 0; }, std::chrono::seconds{ 2 } );
                first_fire_ns.push_back( to_ns( clk::duration{ started_at.load( std::memory_order_relaxed ) } - t_fire.time_since_epoch() ) );
                wait_until( [&] { return batch_done.load( std::memory_order_acquire ) == batch; }, std::chrono::seconds{ 2 } );
                batch_ns.push_back( to_ns( clk::now() - t_fire ) );

                holder.join();
                watchdog.join();
                drain.push_back( drain_ns( shop ) );
                sampling.store( false, std::memory_order_relaxed );
                sampler.join();
                peak_stale            = std::max( peak_stale           , sampled_peak.load( std::memory_order_relaxed ) - std::min( baseline, sampled_peak.load( std::memory_order_relaxed ) ) );
                peak_stale_at_release = std::max( peak_stale_at_release, at_release - std::min( baseline, at_release ) );
                for ( auto & t : per_thread ) spread_ns.insert( spread_ns.end(), t.begin(), t.end() );
            }
            std::println( "busy [spreaders={} participants={} rounds={} spreads_per_thread_cap={} hold_cap_ms={}] spread_{} spreads_done={} capped_rounds={} short_holds={} allocs_per_spread={:.3f} stale_peak={} stale_at_release_peak={}",
                spreaders, participants, rounds, spreads, hold_cap.count(), fmt_summary( "ns", summarize( spread_ns ) ), spreads_done, capped, short_holds,
                spreads_done ? static_cast<double>( allocs ) / static_cast<double>( spreads_done ) : 0.0, peak_stale, peak_stale_at_release );
            std::println( "busy_after [spreaders={}] first_fire_{} batch_of_{}_{} drain_{}",
                spreaders, fmt_summary( "ns", summarize( std::move( first_fire_ns ) ) ), 4 * participants,
                fmt_summary( "ns", summarize( std::move( batch_ns ) ) ), fmt_summary( "ns", summarize( std::move( drain ) ) ) );
        }
    }

    //--------------------------------------------------------------------------
    // locality
    //--------------------------------------------------------------------------
    struct cache_sizes { std::size_t l2, llc; };
    cache_sizes detect_caches()
    {
        cache_sizes c{ 0, 0 };
#   if defined( _WIN32 )
        DWORD len{ 0 };
        GetLogicalProcessorInformationEx( RelationCache, nullptr, &len );
        std::vector<char> buf( len );
        if ( len && GetLogicalProcessorInformationEx( RelationCache, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>( buf.data() ), &len ) )
        {
            for ( DWORD off{ 0 }; off < len; )
            {
                auto const & info{ *reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>( buf.data() + off ) };
                if ( info.Relationship == RelationCache && info.Cache.Type != CacheInstruction )
                {
                    if ( info.Cache.Level == 2 ) c.l2  = std::max<std::size_t>( c.l2 , info.Cache.CacheSize );
                    if ( info.Cache.Level >= 2 ) c.llc = std::max<std::size_t>( c.llc, info.Cache.CacheSize );
                }
                off += info.Size;
            }
        }
#   elif defined( __APPLE__ )
        auto const get{ []( char const * const name ) -> std::size_t { std::uint64_t v{ 0 }; std::size_t sz{ sizeof( v ) }; return sysctlbyname( name, &v, &sz, nullptr, 0 ) == 0 ? static_cast<std::size_t>( v ) : 0; } };
        c.l2  = get( "hw.perflevel0.l2cachesize" ); if ( !c.l2 ) c.l2 = get( "hw.l2cachesize" );
        c.llc = std::max( get( "hw.l3cachesize" ), c.l2 ); // Apple: the (per-cluster) L2 is the last level visible to the CPU
#   else
#       ifdef _SC_LEVEL2_CACHE_SIZE
        if ( auto const v{ ::sysconf( _SC_LEVEL2_CACHE_SIZE ) }; v > 0 ) c.l2  = static_cast<std::size_t>( v );
        if ( auto const v{ ::sysconf( _SC_LEVEL3_CACHE_SIZE ) }; v > 0 ) c.llc = static_cast<std::size_t>( v );
#       endif
        auto const sysfs{ []( int const index ) -> std::size_t
        {
            auto const path{ std::format( "/sys/devices/system/cpu/cpu0/cache/index{}/size", index ) };
            auto const f{ std::fopen( path.c_str(), "r" ) };
            if ( !f ) return 0;
            unsigned long v{ 0 }; char unit{ 0 };
            auto const n{ std::fscanf( f, "%lu%c", &v, &unit ) };
            std::fclose( f );
            if ( n < 1 ) return 0;
            return v * ( unit == 'K' ? 1024UL : unit == 'M' ? 1024UL * 1024 : 1UL );
        } };
        if ( !c.l2  ) c.l2  = sysfs( 2 );
        if ( !c.llc ) c.llc = sysfs( 3 );
#   endif
        if ( !c.l2  ) c.l2  = 1u << 20;
        if ( !c.llc || c.llc < c.l2 ) c.llc = std::max<std::size_t>( c.l2, 32u << 20 );
        return c;
    }

    constexpr std::size_t floats_per_line{ 16 };   // one iteration = one 64-byte line
    constexpr std::size_t lines_per_page { 64 };   // owner tracking granularity: 4 KiB

    thread_local std::uint8_t this_thread_tag{ 0 };
    constinit std::atomic<std::uint8_t> next_thread_tag{ 1 };
    std::uint8_t thread_tag() noexcept
    {
        if ( !this_thread_tag ) this_thread_tag = next_thread_tag.fetch_add( 1, std::memory_order_relaxed );
        return this_thread_tag;
    }

    // Real per-element work: a short dependent chain per float, written back.
    inline void process_lines( float * __restrict const data, std::size_t const first_line, std::size_t const end_line ) noexcept
    {
        auto * const p{ data + first_line * floats_per_line };
        auto const n{ ( end_line - first_line ) * floats_per_line };
        for ( std::size_t i{ 0 }; i < n; ++i )
        {
            auto x{ p[ i ] };
            for ( int k{ 0 }; k < 8; ++k ) x = x * 0.999f + 0.001f;
            p[ i ] = x;
        }
    }

    void bench_locality( shop_t & shop, options const & opt )
    {
        auto const caches{ detect_caches() };
        std::println( "locality_caches l2_bytes={} llc_bytes={}", caches.l2, caches.llc );
        std::vector<std::size_t> sizes{ caches.l2, caches.llc / 2, caches.llc, 2 * caches.llc, 4 * caches.llc, 8 * caches.llc };
        std::ranges::sort( sizes );
        sizes.erase( std::ranges::unique( sizes ).begin(), sizes.end() );
        std::erase_if( sizes, [&]( std::size_t const b ) { return b < caches.l2; } );
        auto const max_bytes{ opt.max_mb << 20 };
        for ( auto const bytes_wanted : sizes )
        {
            if ( bytes_wanted > max_bytes ) { std::println( "locality [bytes={}] skipped (over --max-mb)", bytes_wanted ); continue; }
            auto const lines{ std::max<std::size_t>( lines_per_page, bytes_wanted / ( floats_per_line * sizeof( float ) ) ) };
            if ( lines > std::numeric_limits<iterations_t>::max() ) continue;
            auto const elements{ lines * floats_per_line };
            auto const pages   { ( lines + lines_per_page - 1 ) / lines_per_page };
            std::unique_ptr<float[]> data{ new float[ elements ] };
            for ( std::size_t i{ 0 }; i < elements; ++i ) data[ i ] = static_cast<float>( i & 1023 ) * 0.001f;
            std::unique_ptr<std::atomic<std::uint8_t>[]> owner{ new std::atomic<std::uint8_t>[ pages ] };
            std::vector<std::uint8_t> previous( pages, 0 );

            // About 4 GB of traffic per size (at least 4 passes).
            auto const passes{ opt.reps( static_cast<std::uint32_t>( std::clamp<std::size_t>( ( std::size_t{ 4 } << 30 ) / ( elements * sizeof( float ) ), 4, 4096 ) ) ) };

            // One thread, for the speedup.
            for ( int w{ 0 }; w < 2; ++w ) process_lines( data.get(), 0, lines );
            auto const st0{ clk::now() };
            for ( std::uint32_t p{ 0 }; p < std::max<std::uint32_t>( 2, passes / 4 ); ++p ) process_lines( data.get(), 0, lines );
            auto const serial_ns_per_pass{ to_ns( clk::now() - st0 ) / std::max<std::uint32_t>( 2, passes / 4 ) };

            auto const work{ [&]( iterations_t const b, iterations_t const e ) noexcept
            {
                process_lines( data.get(), b, e );
                auto const tag{ thread_tag() };
                for ( auto pg{ b / lines_per_page }; pg <= ( e - 1 ) / lines_per_page; ++pg ) owner[ pg ].store( tag, std::memory_order_relaxed );
            } };
            for ( int w{ 0 }; w < 2; ++w ) shop.spread_the_sweat( static_cast<iterations_t>( lines ), work ); // warmup
            for ( std::size_t pg{ 0 }; pg < pages; ++pg ) previous[ pg ] = owner[ pg ].load( std::memory_order_relaxed );

            std::vector<double> t; t.reserve( passes );
            std::uint64_t same_owner{ 0 };
            auto const a0{ allocations() };
            for ( std::uint32_t p{ 0 }; p < passes; ++p )
            {
                auto const t0{ clk::now() };
                shop.spread_the_sweat( static_cast<iterations_t>( lines ), work );
                t.push_back( to_ns( clk::now() - t0 ) );
                for ( std::size_t pg{ 0 }; pg < pages; ++pg )
                {
                    auto const o{ owner[ pg ].load( std::memory_order_relaxed ) };
                    same_owner += ( o == previous[ pg ] );
                    previous[ pg ] = o;
                }
            }
            auto const a1{ allocations() };
            auto const s{ summarize( t ) };
            escape( data.get() );
            std::println( "locality [bytes={} passes={}] pass_{} ns_per_element_p50={:.3f} speedup_p50={:.2f} same_thread_pages={:.3f} allocs_per_spread={:.3f}",
                elements * sizeof( float ), passes, fmt_summary( "ns", s ), s.p50 / static_cast<double>( elements ),
                serial_ns_per_pass / s.p50, static_cast<double>( same_owner ) / static_cast<double>( pages * passes ),
                static_cast<double>( a1 - a0 ) / passes );
        }
    }

    //--------------------------------------------------------------------------
    // Work of a known length: spin_work() calibrated once per run
    //--------------------------------------------------------------------------
    double g_ns_per_round{ 1.0 };

    void calibrate() noexcept
    {
        spin_work( 1'000'000 ); // warm up the core's clock
        double best{ std::numeric_limits<double>::max() };
        for ( int i{ 0 }; i < 5; ++i )
        {
            auto const t0{ clk::now() };
            spin_work( 4'000'000 );
            best = std::min( best, to_ns( clk::now() - t0 ) / 4'000'000.0 );
        }
        g_ns_per_round = best;
    }

    std::uint32_t rounds_for( double const ns ) noexcept { return std::max<std::uint32_t>( 1, static_cast<std::uint32_t>( ns / g_ns_per_round ) ); }

    // What the calibrated work of 20 us takes, measured (the header prints it).
    double check_20us() noexcept
    {
        double best{ std::numeric_limits<double>::max() };
        for ( int i{ 0 }; i < 20; ++i ) { auto const t0{ clk::now() }; spin_work( rounds_for( 20e3 ) ); best = std::min( best, to_ns( clk::now() - t0 ) ); }
        return best;
    }

    //--------------------------------------------------------------------------
    // Who took part in a spread, and when: every iteration notes its thread's
    // first iteration of the current spread (a thread-local check, then one
    // store per thread and spread).
    //--------------------------------------------------------------------------
    constexpr unsigned max_thread_tags{ 256 };

    struct arrivals
    {
        std::atomic<std::int64_t>  first[ max_thread_tags ]{};
        std::atomic<std::uint32_t> generation{ 0 };
        std::int64_t               start{ 0 };

        void begin() noexcept
        {
            for ( auto & f : first ) f.store( 0, std::memory_order_relaxed );
            start = clk::now().time_since_epoch().count();
            generation.fetch_add( 1, std::memory_order_release );
        }

        void note() noexcept
        {
            thread_local arrivals const * seen_in        { nullptr };
            thread_local std::uint32_t    seen_generation{ 0 };
            auto const g{ generation.load( std::memory_order_relaxed ) };
            if ( ( seen_in == this ) && ( seen_generation == g ) ) [[ likely ]] return;
            seen_in = this; seen_generation = g;
            auto & slot{ first[ thread_tag() ] };
            std::int64_t expected{ 0 };
            slot.compare_exchange_strong( expected, clk::now().time_since_epoch().count(), std::memory_order_relaxed );
        }

        // Participants, and the times (ns after begin()) at which the 2nd, the
        // half-th and the last of them ran their first iteration.
        struct result { unsigned participants; double second, half, last; };
        result collect( unsigned const half ) const
        {
            std::vector<double> t;
            for ( auto const & f : first )
                if ( auto const v{ f.load( std::memory_order_relaxed ) } ) t.push_back( static_cast<double>( v - start ) * clk::period::num * 1e9 / clk::period::den );
            std::ranges::sort( t );
            auto const at{ [&]( unsigned const k ) { return ( t.size() >= k ) ? t[ k - 1 ] : -1.0; } };
            return { static_cast<unsigned>( t.size() ), at( 2 ), at( std::max( 2u, half ) ), t.empty() ? -1.0 : t.back() };
        }
    }; // struct arrivals

    // The statistics a spread row reports beside its timing.
    struct participation
    {
        std::vector<double> participants, second, half, last;
        std::uint32_t       reached_half{ 0 };
        unsigned            half_of{ 0 };

        explicit participation( unsigned const half_of_them ) : half_of{ half_of_them } {}

        void add( arrivals::result const r )
        {
            participants.push_back( r.participants );
            if ( r.second >= 0 ) second.push_back( r.second );
            if ( r.participants >= half_of ) { half.push_back( r.half ); ++reached_half; }
            last.push_back( r.last );
        }
        std::string format() const
        {
            auto p{ participants };
            std::ranges::sort( p );
            double sum{ 0 }; for ( auto const x : p ) sum += x;
            auto const n{ p.size() };
            return std::format( "participants_mean={:.2f} participants_p10={:.0f} participants_min={:.0f} reached_half={}/{} {} {} {}",
                n ? sum / static_cast<double>( n ) : 0.0, n ? p[ n / 10 ] : 0.0, n ? p.front() : 0.0, reached_half, n,
                fmt_arrival( "arrive_2nd", second ), fmt_arrival( std::format( "arrive_{}th", half_of ), half ), fmt_arrival( "arrive_last", last ) );
        }
        static std::string fmt_arrival( std::string_view const prefix, std::vector<double> v )
        {
            auto const s{ summarize( std::move( v ) ) };
            return std::format( "{0}_p50={1:.0f} {0}_p99={2:.0f} {0}_max={3:.0f}", prefix, s.p50, s.p99, s.max );
        }
    }; // struct participation

    unsigned participants_of( shop_t const & shop ) noexcept { return static_cast<unsigned>( shop.number_of_workers() ); }

    // One spread, timed, with who took part; adds the allocations made during
    // the call (and only those: the harness's own bookkeeping allocates too).
    template <typename Body>
    double timed_spread( shop_t & shop, arrivals & a, std::uint64_t & allocs, iterations_t const iterations, Body const & body )
    {
        a.begin();
        auto const a0{ allocations() };
        auto const t0{ clk::now() };
        shop.spread_the_sweat( iterations, [&]( iterations_t const b, iterations_t const e ) noexcept { a.note(); body( b, e ); } );
        auto const t1{ clk::now() };
        allocs += allocations() - a0;
        return to_ns( t1 - t0 );
    }

    //--------------------------------------------------------------------------
    // work (W1, W2): spreads of real work
    //--------------------------------------------------------------------------
    enum class pool_state { spinning, sleeping };

    void bench_work_row( shop_t & shop, options const & opt, char const * const id, iterations_t const iterations, double const ns_per_iteration, std::uint32_t const reps_wanted, pool_state const state )
    {
        auto const rounds{ rounds_for( ns_per_iteration ) };
        auto const body  { [rounds]( iterations_t const b, iterations_t const e ) noexcept { for ( auto i{ b }; i < e; ++i ) spin_work( rounds ); } };
        auto const reps  { opt.reps( reps_wanted ) };
        auto const half  { participants_of( shop ) / 2 };
        auto       a     { std::make_unique<arrivals>() };
        std::uint64_t allocs{ 0 };
        for ( std::uint32_t i{ 0 }; i < std::max<std::uint32_t>( 1, reps / 10 ); ++i ) timed_spread( shop, *a, allocs, iterations, body ); // warmup
        allocs = 0;
        std::vector<double> t; t.reserve( reps );
        participation p{ half };
        events_seen.join_ns.clear(); events_seen.join_ns.reserve( reps );
        for ( std::uint32_t r{ 0 }; r < reps; ++r )
        {
            // A settle time lets the workers fall asleep: the spread then
            // starts on a sleeping pool.
            if ( state == pool_state::sleeping ) std::this_thread::sleep_for( std::chrono::microseconds{ opt.settle_us } );
            events_seen.time_joins.store( true, std::memory_order_relaxed );
            t.push_back( timed_spread( shop, *a, allocs, iterations, body ) );
            events_seen.time_joins.store( false, std::memory_order_relaxed );
            p.add( a->collect( half ) );
        }
        auto const serial{ ns_per_iteration * iterations };
        auto const s{ summarize( t ) };
        std::println( "work [{} iterations={} ns_per_iteration={:.0f} reps={} pool={}] {} speedup_p50={:.2f} {} allocs_per_spread={:.3f} {}",
            id, iterations, ns_per_iteration, reps, ( state == pool_state::sleeping ) ? std::format( "sleeping settle_us={}", opt.settle_us ) : std::string{ "spinning" },
            fmt_summary( "ns", s ), serial / s.p50, p.format(), static_cast<double>( allocs ) / reps,
            fmt_summary( "caller_join_ns", summarize( events_seen.join_ns ) ) );
    }

    void bench_work( shop_t & shop, options const & opt )
    {
        auto const participants{ static_cast<iterations_t>( participants_of( shop ) ) };
        for ( auto const state : { pool_state::spinning, pool_state::sleeping } )
        {
            bench_work_row( shop, opt, "W1", participants, 20'000, 300, state );
            bench_work_row( shop, opt, "W2", 1024        ,  1'000, 300, state );
        }
    }

    // ramp (W3): one spread of a given total length, as many iterations as
    // there are participants: how fast the workers arrive.
    void bench_ramp( shop_t & shop, options const & opt )
    {
        auto const participants{ static_cast<iterations_t>( participants_of( shop ) ) };
        struct { char const * id; double total_ns; std::uint32_t reps; } const cases[]{ { "W3_50us", 50e3, 400 }, { "W3_200us", 200e3, 300 }, { "W3_1ms", 1e6, 200 }, { "W3_10ms", 10e6, 40 } };
        for ( auto const state : { pool_state::spinning, pool_state::sleeping } )
            for ( auto const c : cases )
                bench_work_row( shop, opt, c.id, participants, c.total_ns / participants, c.reps, state );
    }

    //--------------------------------------------------------------------------
    // nested_work (N4-N6): nests with real work in the leaves
    //--------------------------------------------------------------------------
    struct work_nest
    {
        shop_t                   & shop;
        arrivals                 & a;
        std::vector<unsigned>      fanout; // per level, outermost first
        std::uint32_t              leaf_rounds;
        std::atomic<std::uint64_t> leaves{ 0 };
        std::atomic<std::uint64_t> spreads{ 0 };

        void level( std::size_t const depth ) noexcept
        {
            spreads.fetch_add( 1, std::memory_order_relaxed );
            shop.spread_the_sweat( fanout[ depth ], [this, depth]( iterations_t const b, iterations_t const e ) noexcept
            {
                for ( auto i{ b }; i < e; ++i )
                {
                    if ( depth + 1 == fanout.size() ) { a.note(); spin_work( leaf_rounds ); leaves.fetch_add( 1, std::memory_order_relaxed ); }
                    else                              level( depth + 1 );
                }
            } );
        }
    }; // struct work_nest

    void bench_nested_work( shop_t & shop, options const & opt )
    {
        auto const participants{ participants_of( shop ) };
        struct { char const * id; std::vector<unsigned> fanout; double leaf_ns; std::uint32_t reps; } const cases[]
        {
            { "N4", { participants, participants }, 20e3 , 30 },
            { "N5", { 8, 8, 8 }                   , 100e3, 30 },
            { "N6", { 4, 256 }                    , 20e3 , 30 },
        };
        for ( auto const & c : cases )
        {
            auto const     reps{ opt.reps( c.reps ) };
            auto           a   { std::make_unique<arrivals>() };
            work_nest      n{ shop, *a, c.fanout, rounds_for( c.leaf_ns ) };
            std::uint64_t expected{ 1 };
            for ( auto const f : c.fanout ) expected *= f;
            a->begin(); n.level( 0 ); // warmup
            std::vector<double> t; t.reserve( reps );
            participation p{ participants / 2 };
            std::uint32_t errors{ 0 };
            std::uint64_t allocs{ 0 };
            n.spreads.store( 0, std::memory_order_relaxed );
            for ( std::uint32_t r{ 0 }; r < reps; ++r )
            {
                n.leaves.store( 0, std::memory_order_relaxed );
                a->begin();
                auto const a0{ allocations() };
                auto const t0{ clk::now() };
                n.level( 0 );
                t.push_back( to_ns( clk::now() - t0 ) );
                allocs += allocations() - a0;
                p.add( a->collect( participants / 2 ) );
                errors += ( n.leaves.load( std::memory_order_relaxed ) != expected );
            }
            auto const spreads{ n.spreads.load( std::memory_order_relaxed ) };
            if ( errors )
                std::println( "ERROR nested_work [{}] {} of {} top-level spreads did not run every leaf exactly once", c.id, errors, reps );
            auto const s{ summarize( t ) };
            std::println( "nested_work [{} leaves={} leaf_ns={:.0f} reps={}] {} speedup_p50={:.2f} {} spreads_per_rep={} allocs_per_spread={:.3f}",
                c.id, expected, c.leaf_ns, reps, fmt_summary( "ns", s ), c.leaf_ns * static_cast<double>( expected ) / s.p50, p.format(),
                spreads / reps, static_cast<double>( allocs ) / static_cast<double>( spreads ) );
        }
    }

    //--------------------------------------------------------------------------
    // locsweep: repeated passes over one array at many sizes (fractions of the
    // last-level cache, or --loc-mb), with three kernels:
    //   chain  the locality scenario's work (a dependent chain per float),
    //   stream one multiply-add per float: the memory bandwidth decides,
    //   gather one dependent read per line from a table as large as the array,
    //          at a pseudo-random place: the memory latency decides.
    // Each row reports the pass time, who took part and when the last of them
    // arrived, and how long the caller waited for the workers.
    //--------------------------------------------------------------------------
    enum class kernel : std::uint8_t { chain, stream, gather };

    inline void stream_lines( float * __restrict const data, std::size_t const first_line, std::size_t const end_line ) noexcept
    {
        auto * const p{ data + first_line * floats_per_line };
        auto const n{ ( end_line - first_line ) * floats_per_line };
        for ( std::size_t i{ 0 }; i < n; ++i ) p[ i ] = p[ i ] * 0.999f + 0.001f;
    }

    inline void gather_lines( float * __restrict const data, float const * __restrict const table, std::size_t const table_mask, std::size_t const first_line, std::size_t const end_line ) noexcept
    {
        for ( auto line{ first_line }; line < end_line; ++line )
        {
            auto const at{ ( line * 0x9E3779B97F4A7C15ULL >> 17 ) & table_mask };
            data[ line * floats_per_line ] += table[ at * floats_per_line ];
        }
    }

    std::vector<std::size_t> locsweep_sizes( options const & opt, cache_sizes const caches )
    {
        std::vector<std::size_t> sizes;
        if ( !opt.loc_mb.empty() )
        {
            std::string_view rest{ opt.loc_mb };
            while ( !rest.empty() )
            {
                auto const comma{ rest.find( ',' ) };
                sizes.push_back( std::strtoull( std::string{ rest.substr( 0, comma ) }.c_str(), nullptr, 10 ) << 20 );
                if ( comma == std::string_view::npos ) break;
                rest.remove_prefix( comma + 1 );
            }
        }
        else
        {
            for ( auto const eighths : { 1, 2, 3, 4, 5, 6, 8, 16 } )
                sizes.push_back( caches.llc * static_cast<std::size_t>( eighths ) / 8 );
        }
        return sizes;
    }

    void bench_locsweep( shop_t & shop, options const & opt )
    {
        auto const caches{ detect_caches() };
        auto const half  { participants_of( shop ) / 2 };
        std::println( "locsweep_caches l2_bytes={} llc_bytes={}", caches.l2, caches.llc );
        for ( auto const k : { kernel::chain, kernel::stream, kernel::gather } )
        {
            if ( !opt.kernels.empty() && opt.kernels.find( k == kernel::chain ? "chain" : k == kernel::stream ? "stream" : "gather" ) == std::string::npos ) continue;
            for ( auto const bytes_wanted : locsweep_sizes( opt, caches ) )
            {
                if ( bytes_wanted > ( opt.max_mb << 20 ) ) continue;
                auto const lines{ std::max<std::size_t>( lines_per_page, bytes_wanted / ( floats_per_line * sizeof( float ) ) ) };
                if ( lines > std::numeric_limits<iterations_t>::max() ) continue;
                auto const elements{ lines * floats_per_line };
                auto const pages   { ( lines + lines_per_page - 1 ) / lines_per_page };
                std::unique_ptr<float[]> data{ new float[ elements ] };
                for ( std::size_t i{ 0 }; i < elements; ++i ) data[ i ] = static_cast<float>( i & 1023 ) * 0.001f;
                std::unique_ptr<float[]> table;
                std::size_t table_mask{ 0 };
                if ( k == kernel::gather )
                {
                    auto table_lines{ std::size_t{ 1 } };
                    while ( table_lines * 2 <= lines ) table_lines *= 2;
                    table.reset( new float[ table_lines * floats_per_line ] );
                    for ( std::size_t i{ 0 }; i < table_lines * floats_per_line; ++i ) table[ i ] = static_cast<float>( i & 255 ) * 0.01f;
                    table_mask = table_lines - 1;
                }
                std::unique_ptr<std::atomic<std::uint8_t>[]> owner{ new std::atomic<std::uint8_t>[ pages ] };
                std::vector<std::uint8_t> previous( pages, 0 );
                auto const traffic{ ( k == kernel::gather ) ? ( std::size_t{ 1 } << 30 ) : ( std::size_t{ 2 } << 30 ) };
                auto const passes{ opt.reps( static_cast<std::uint32_t>( std::clamp<std::size_t>( traffic / ( elements * sizeof( float ) ), 8, 2048 ) ) ) };
                auto const body{ [&]( iterations_t const b, iterations_t const e ) noexcept
                {
                    switch ( k )
                    {
                        case kernel::chain : process_lines( data.get(), b, e ); break;
                        case kernel::stream: stream_lines ( data.get(), b, e ); break;
                        case kernel::gather: gather_lines ( data.get(), table.get(), table_mask, b, e ); break;
                    }
                    auto const tag{ thread_tag() };
                    for ( auto pg{ b / lines_per_page }; pg <= ( e - 1 ) / lines_per_page; ++pg ) owner[ pg ].store( tag, std::memory_order_relaxed );
                } };
                auto a{ std::make_unique<arrivals>() };
                std::uint64_t allocs{ 0 };
                for ( int w{ 0 }; w < 2; ++w ) timed_spread( shop, *a, allocs, static_cast<iterations_t>( lines ), body );
                for ( std::size_t pg{ 0 }; pg < pages; ++pg ) previous[ pg ] = owner[ pg ].load( std::memory_order_relaxed );
                allocs = 0;
                std::vector<double> t; t.reserve( passes );
                participation p{ half };
                std::uint64_t same_owner{ 0 };
                events_seen.join_ns.clear(); events_seen.join_ns.reserve( passes );
                for ( std::uint32_t pass{ 0 }; pass < passes; ++pass )
                {
                    events_seen.time_joins.store( true, std::memory_order_relaxed );
                    t.push_back( timed_spread( shop, *a, allocs, static_cast<iterations_t>( lines ), body ) );
                    events_seen.time_joins.store( false, std::memory_order_relaxed );
                    p.add( a->collect( half ) );
                    for ( std::size_t pg{ 0 }; pg < pages; ++pg )
                    {
                        auto const o{ owner[ pg ].load( std::memory_order_relaxed ) };
                        same_owner += ( o == previous[ pg ] );
                        previous[ pg ] = o;
                    }
                }
                escape( data.get() );
                std::println( "locsweep [kernel={} bytes={} llc_fraction={:.3f} passes={}] {} ns_per_line_p50={:.3f} same_thread_pages={:.3f} {} allocs_per_spread={:.3f} {}",
                    k == kernel::chain ? "chain" : k == kernel::stream ? "stream" : "gather", elements * sizeof( float ),
                    static_cast<double>( elements * sizeof( float ) ) / static_cast<double>( caches.llc ), passes,
                    fmt_summary( "ns", summarize( t ) ), summarize( t ).p50 / static_cast<double>( lines ),
                    static_cast<double>( same_owner ) / static_cast<double>( pages * passes ), p.format(),
                    static_cast<double>( allocs ) / passes, fmt_summary( "caller_join_ns", summarize( events_seen.join_ns ) ) );
            }
        }
    }

    //--------------------------------------------------------------------------
    // uneven: spreads whose iterations cost different amounts, the total fixed
    // (participants x 200 us and participants x 2 ms of one-thread work):
    //   flat       every iteration the same (the control),
    //   ramp_up    the cost grows with the index (a triangular loop),
    //   ramp_down  the cost falls with the index,
    //   spikes     one iteration in 64, at seeded random places, costs 32x,
    //   tail16     the last sixteenth of the iterations cost 16x.
    // Back to back, so the pool spins between the spreads.
    //--------------------------------------------------------------------------
    void bench_uneven( shop_t & shop, options const & opt )
    {
        auto const participants{ participants_of( shop ) };
        auto const half        { participants / 2 };
        constexpr iterations_t n{ 4096 };
        enum class profile : std::uint8_t { flat, ramp_up, ramp_down, spikes, tail16 };
        constexpr char const * names[]{ "flat", "ramp_up", "ramp_down", "spikes", "tail16" };
        for ( auto const total_per_participant_ns : { 200e3, 2e6 } )
        {
            for ( auto const pr : { profile::flat, profile::ramp_up, profile::ramp_down, profile::spikes, profile::tail16 } )
            {
                std::vector<double> weight( n, 1.0 );
                std::mt19937_64 rng{ 12345 };
                for ( iterations_t i{ 0 }; i < n; ++i )
                {
                    switch ( pr )
                    {
                        case profile::flat     : break;
                        case profile::ramp_up  : weight[ i ] = static_cast<double>( i + 1 ); break;
                        case profile::ramp_down: weight[ i ] = static_cast<double>( n - i ); break;
                        case profile::spikes   : weight[ i ] = ( rng() % 64 == 0 ) ? 32.0 : 1.0; break;
                        case profile::tail16   : weight[ i ] = ( i >= n - n / 16 ) ? 16.0 : 1.0; break;
                    }
                }
                double sum{ 0 }; for ( auto const w : weight ) sum += w;
                auto const total_ns{ total_per_participant_ns * participants };
                std::vector<std::uint32_t> rounds( n );
                double nominal{ 0 };
                for ( iterations_t i{ 0 }; i < n; ++i ) { rounds[ i ] = rounds_for( total_ns * weight[ i ] / sum ); nominal += rounds[ i ] * g_ns_per_round; }
                auto const body{ [&]( iterations_t const b, iterations_t const e ) noexcept { for ( auto i{ b }; i < e; ++i ) spin_work( rounds[ i ] ); } };
                auto const reps{ opt.reps( total_per_participant_ns < 1e6 ? 200 : 40 ) };
                auto a{ std::make_unique<arrivals>() };
                std::uint64_t allocs{ 0 };
                for ( std::uint32_t w{ 0 }; w < std::max<std::uint32_t>( 1, reps / 10 ); ++w ) timed_spread( shop, *a, allocs, n, body );
                allocs = 0;
                std::vector<double> t; t.reserve( reps );
                participation p{ half };
                events_seen.join_ns.clear(); events_seen.join_ns.reserve( reps );
                for ( std::uint32_t r{ 0 }; r < reps; ++r )
                {
                    events_seen.time_joins.store( true, std::memory_order_relaxed );
                    t.push_back( timed_spread( shop, *a, allocs, n, body ) );
                    events_seen.time_joins.store( false, std::memory_order_relaxed );
                    p.add( a->collect( half ) );
                }
                auto const s{ summarize( t ) };
                std::println( "uneven [profile={} iterations={} serial_ns={:.0f} reps={}] {} speedup_p50={:.2f} {} allocs_per_spread={:.3f} {}",
                    names[ static_cast<int>( pr ) ], n, nominal, reps, fmt_summary( "ns", s ), nominal / s.p50, p.format(),
                    static_cast<double>( allocs ) / reps, fmt_summary( "caller_join_ns", summarize( events_seen.join_ns ) ) );
            }
        }
    }

    //--------------------------------------------------------------------------
    // nested_widths: nests whose levels differ in width:
    //   NW1 an outer spread of 2, each an inner one of 256 x 10 us,
    //   NW2 an outer spread as wide as the pool, each an inner one of 4 x 10 us,
    //   NW3 an outer spread of 8 whose inner spreads have 1, 2, 4 ... 128
    //       iterations of 10 us,
    //   NW4 three levels of 3, 5 and 7, 20 us leaves,
    //   NW5 a binary tree eight levels deep, 10 us leaves (divide and conquer).
    //--------------------------------------------------------------------------
    struct widths_nest
    {
        shop_t                   & shop;
        arrivals                 & a;
        std::vector<unsigned>      fanout;  // per level, outermost first
        bool                       doubling; // NW3: the inner width is 1 << the outer index
        std::uint32_t              leaf_rounds;
        std::atomic<std::uint64_t> leaves { 0 };
        std::atomic<std::uint64_t> spreads{ 0 };

        unsigned width( std::size_t const depth, unsigned const parent_index ) const noexcept { return ( doubling && depth == 1 ) ? ( 1u << parent_index ) : fanout[ depth ]; }

        std::uint64_t expected( std::size_t const depth = 0, unsigned const parent_index = 0 ) const noexcept
        {
            std::uint64_t total{ 0 };
            for ( unsigned i{ 0 }; i < width( depth, parent_index ); ++i ) total += ( depth + 1 == fanout.size() ) ? 1 : expected( depth + 1, i );
            return total;
        }

        void level( std::size_t const depth, unsigned const parent_index ) noexcept
        {
            spreads.fetch_add( 1, std::memory_order_relaxed );
            shop.spread_the_sweat( width( depth, parent_index ), [this, depth]( iterations_t const b, iterations_t const e ) noexcept
            {
                for ( auto i{ b }; i < e; ++i )
                {
                    if ( depth + 1 == fanout.size() ) { a.note(); spin_work( leaf_rounds ); leaves.fetch_add( 1, std::memory_order_relaxed ); }
                    else                              level( depth + 1, static_cast<unsigned>( i ) );
                }
            } );
        }
    }; // struct widths_nest

    void bench_nested_widths( shop_t & shop, options const & opt )
    {
        auto const participants{ participants_of( shop ) };
        struct { char const * id; std::vector<unsigned> fanout; bool doubling; double leaf_ns; std::uint32_t reps; } const cases[]
        {
            { "NW1", { 2, 256 }                         , false, 10e3, 40 },
            { "NW2", { participants, 4 }                , false, 10e3, 60 },
            { "NW3", { 8, 0 }                           , true , 10e3, 60 },
            { "NW4", { 3, 5, 7 }                        , false, 20e3, 60 },
            { "NW5", { 2, 2, 2, 2, 2, 2, 2, 2 }         , false, 10e3, 60 },
        };
        for ( auto const & c : cases )
        {
            auto const  reps{ opt.reps( c.reps ) };
            auto        a   { std::make_unique<arrivals>() };
            widths_nest n{ shop, *a, c.fanout, c.doubling, rounds_for( c.leaf_ns ) };
            auto const  expected{ n.expected() };
            a->begin(); n.level( 0, 0 ); // warmup
            std::vector<double> t; t.reserve( reps );
            participation p{ participants / 2 };
            std::uint32_t errors{ 0 };
            std::uint64_t allocs{ 0 };
            n.spreads.store( 0, std::memory_order_relaxed );
            for ( std::uint32_t r{ 0 }; r < reps; ++r )
            {
                n.leaves.store( 0, std::memory_order_relaxed );
                a->begin();
                auto const a0{ allocations() };
                auto const t0{ clk::now() };
                n.level( 0, 0 );
                t.push_back( to_ns( clk::now() - t0 ) );
                allocs += allocations() - a0;
                p.add( a->collect( participants / 2 ) );
                errors += ( n.leaves.load( std::memory_order_relaxed ) != expected );
            }
            auto const spreads{ n.spreads.load( std::memory_order_relaxed ) };
            if ( errors )
                std::println( "ERROR nested_widths [{}] {} of {} top-level spreads did not run every leaf exactly once", c.id, errors, reps );
            auto const s{ summarize( t ) };
            std::println( "nested_widths [{} leaves={} leaf_ns={:.0f} reps={}] {} speedup_p50={:.2f} {} spreads_per_rep={} allocs_per_spread={:.3f}",
                c.id, expected, c.leaf_ns, reps, fmt_summary( "ns", s ), c.leaf_ns * static_cast<double>( expected ) / s.p50, p.format(),
                spreads / reps, static_cast<double>( allocs ) / static_cast<double>( spreads ) );
        }
    }

    //--------------------------------------------------------------------------
    // after_short (B2): a long spread right after a short one
    //--------------------------------------------------------------------------
    void bench_after_short( shop_t & shop, options const & opt )
    {
        auto const participants{ static_cast<iterations_t>( participants_of( shop ) ) };
        auto const reps        { opt.reps( 100 ) };
        auto const short_rounds{ rounds_for( 10e3 / participants ) };
        auto const long_rounds { rounds_for( 10e6 / participants ) };
        auto       a           { std::make_unique<arrivals>() };
        std::vector<double> t; t.reserve( reps );
        participation p{ participants / 2 };
        std::uint64_t allocs{ 0 };
        for ( std::uint32_t r{ 0 }; r < reps; ++r )
        {
            wait_until( [&] { return items( shop ) == 0; }, std::chrono::milliseconds{ 20 } );
            std::this_thread::sleep_for( std::chrono::microseconds{ opt.settle_us } ); // the workers fall asleep
            auto const a0{ allocations() };
            shop.spread_the_sweat( participants, [short_rounds]( iterations_t const b, iterations_t const e ) noexcept { for ( auto i{ b }; i < e; ++i ) spin_work( short_rounds ); } );
            allocs += allocations() - a0;
            t.push_back( timed_spread( shop, *a, allocs, participants, [long_rounds]( iterations_t const b, iterations_t const e ) noexcept { for ( auto i{ b }; i < e; ++i ) spin_work( long_rounds ); } ) );
            p.add( a->collect( participants / 2 ) );
        }
        auto const s{ summarize( t ) };
        std::println( "after_short [B2 iterations={} first_ns=10000 second_ns=10000000 reps={} pool=sleeping settle_us={}] second_{} speedup_p50={:.2f} {} allocs_per_spread={:.3f}",
            participants, reps, opt.settle_us, fmt_summary( "ns", s ), 10e6 / s.p50, p.format(), static_cast<double>( allocs ) / ( 2.0 * reps ) );
    }

    //--------------------------------------------------------------------------
    // freed (B3): every worker held for 5 ms while a 100 ms spread starts
    //--------------------------------------------------------------------------
    void bench_freed( shop_t & shop, options const & opt )
    {
        auto const participants{ static_cast<iterations_t>( participants_of( shop ) ) };
        auto const reps        { opt.reps( 20 ) };
        auto const long_rounds { rounds_for( 100e6 / participants ) };
        auto       a           { std::make_unique<arrivals>() };
        std::vector<double> t; t.reserve( reps );
        participation p{ participants / 2 };
        std::uint32_t short_holds{ 0 };
        for ( std::uint32_t r{ 0 }; r < reps; ++r )
        {
            std::atomic<unsigned    > held    { 0 };
            std::atomic<std::int64_t> deadline{ std::numeric_limits<std::int64_t>::max() };
            std::thread holder{ [&]
            {
                shop.spread_the_sweat( participants, [&]( iterations_t, iterations_t ) noexcept
                {
                    held.fetch_add( 1, std::memory_order_release );
                    while ( clk::now().time_since_epoch().count() < deadline.load( std::memory_order_acquire ) ) std::this_thread::yield();
                } );
            } };
            if ( !wait_until( [&] { return held.load( std::memory_order_acquire ) == participants; }, std::chrono::milliseconds{ 500 } ) )
                ++short_holds;
            deadline.store( ( clk::now() + std::chrono::milliseconds{ 5 } ).time_since_epoch().count(), std::memory_order_release );
            std::uint64_t allocs{ 0 };
            t.push_back( timed_spread( shop, *a, allocs, participants * 16, [long_rounds]( iterations_t const b, iterations_t const e ) noexcept { for ( auto i{ b }; i < e; ++i ) spin_work( long_rounds / 16 ); } ) );
            p.add( a->collect( participants / 2 ) );
            holder.join();
            wait_until( [&] { return items( shop ) == 0; }, std::chrono::milliseconds{ 100 } );
        }
        auto const s{ summarize( t ) };
        std::println( "freed [B3 iterations={} total_ns=100000000 hold_ns=5000000 reps={}] {} {} short_holds={}",
            participants * 16, reps, fmt_summary( "ns", s ), p.format(), short_holds );
    }

    //--------------------------------------------------------------------------
    // fire_busy (F4): fired items while other threads spread W1 continuously
    //--------------------------------------------------------------------------
    void bench_fire_busy( shop_t & shop, options const & opt )
    {
        auto const participants{ static_cast<iterations_t>( participants_of( shop ) ) };
        auto const w1_rounds   { rounds_for( 20e3 ) };
        auto const n           { opt.reps( 50'000 ) };
        for ( unsigned const spreaders : { 1U, 4U } )
        {
            std::atomic<bool>          stop{ false };
            std::atomic<std::uint64_t> spreads{ 0 };
            std::vector<std::thread>   threads;
            for ( unsigned s{ 0 }; s < spreaders; ++s )
                threads.emplace_back( [&]
                {
                    while ( !stop.load( std::memory_order_relaxed ) )
                    {
                        shop.spread_the_sweat( participants, [w1_rounds]( iterations_t const b, iterations_t const e ) noexcept { for ( auto i{ b }; i < e; ++i ) spin_work( w1_rounds ); } );
                        spreads.fetch_add( 1, std::memory_order_relaxed );
                        // A spreader need not ever sleep. Under SCHED_FIFO on
                        // a machine with few CPUs the thread that fires the
                        // items would then never run again without this.
                        std::this_thread::yield();
                    }
                } );
            std::this_thread::sleep_for( std::chrono::milliseconds{ 20 } );
            std::atomic<std::uint32_t> done{ 0 };
            auto const work{ [&done]() noexcept { done.fetch_add( 1, std::memory_order_relaxed ); } };
            auto const s0{ spreads.load( std::memory_order_relaxed ) };
            auto const t0{ clk::now() };
            for ( std::uint32_t i{ 0 }; i < n; ++i ) while ( !shop.fire_and_forget( work ) ) std::this_thread::yield();
            auto const t_submitted{ clk::now() };
            auto const completed{ wait_until( [&] { return done.load( std::memory_order_acquire ) == n; }, std::chrono::seconds{ 60 } ) };
            auto const t_done{ clk::now() };
            auto const s1{ spreads.load( std::memory_order_relaxed ) };
            stop.store( true, std::memory_order_relaxed );
            for ( auto & t : threads ) t.join();
            if ( !completed ) std::println( "ERROR fire_busy [spreaders={}] {} of {} fired items did not run within 60 s", spreaders, n - done.load(), n );
            std::println( "fire_busy [F4 spreaders={} n={}] submit_ns_per_item={:.1f} completion_ns_per_item={:.1f} spreads_meanwhile={}",
                spreaders, n, to_ns( t_submitted - t0 ) / n, to_ns( t_done - t0 ) / n, s1 - s0 );
            wait_until( [&] { return items( shop ) == 0; }, std::chrono::seconds{ 2 } );
        }
    }

    //--------------------------------------------------------------------------
    // concurrent (C1-C3): many outside threads spreading W1 at once. Besides
    // the time of each spread, the row reports how many spreads all callers
    // completed per millisecond (from the start signal to the last return),
    // and per spread how many threads ran its iterations: the time of a
    // single spread alone does not say whether the pool did more work or
    // only shared it differently among the callers.
    //--------------------------------------------------------------------------
    // CPU time of the whole process (workers, callers and any background load).
    double process_cpu_ns() noexcept
    {
#   ifdef _WIN32
        FILETIME c, e, k, u;
        if ( !::GetProcessTimes( ::GetCurrentProcess(), &c, &e, &k, &u ) ) return 0;
        auto const t{ [] ( FILETIME const f ) { return static_cast<double>( ( std::uint64_t{ f.dwHighDateTime } << 32 ) | f.dwLowDateTime ) * 100; } };
        return t( k ) + t( u );
#   else
        rusage r{};
        ::getrusage( RUSAGE_SELF, &r );
        return ( static_cast<double>( r.ru_utime.tv_sec + r.ru_stime.tv_sec ) * 1e9 ) + ( static_cast<double>( r.ru_utime.tv_usec + r.ru_stime.tv_usec ) * 1e3 );
#   endif
    }

    // CPU time of the calling thread (0 where it is not available).
    double thread_cpu_ns() noexcept
    {
#   ifdef _WIN32
        return 0;
#   else
        timespec t{};
        ::clock_gettime( CLOCK_THREAD_CPUTIME_ID, &t );
        return static_cast<double>( t.tv_sec ) * 1e9 + static_cast<double>( t.tv_nsec );
#   endif
    }

    struct spread_participants
    {
        std::uint64_t         const id   { next_id.fetch_add( 1, std::memory_order_relaxed ) };
        std::atomic<unsigned>       count{ 0 };

        // Counts each thread once per spread (a thread that runs chunks of
        // two spreads in turn and returns to this one counts twice: rare).
        void note() noexcept
        {
            thread_local std::uint64_t seen{ 0 };
            if ( std::exchange( seen, id ) != id )
                count.fetch_add( 1, std::memory_order_relaxed );
        }
        static inline constinit std::atomic<std::uint64_t> next_id{ 1 };
    }; // struct spread_participants

    void bench_concurrent( shop_t & shop, options const & opt )
    {
        auto const participants{ static_cast<iterations_t>( participants_of( shop ) ) };
        auto const w1_rounds   { rounds_for( 20e3 ) };
        auto const spreads     { opt.reps( 200 ) };
        for ( unsigned const callers : { 4U, 12U, 64U + 16U } )
        {
            std::vector<std::vector<double>> per_thread    ( callers );
            std::vector<std::vector<double>> per_thread_par( callers );
            std::vector<std::vector<double>> per_thread_off( callers ); // spreads that ran alone: time the caller was off its core
            std::vector<std::vector<double>> per_thread_offall( callers ); // every spread: time the caller was off its core
            std::atomic<unsigned> ready{ 0 };
            std::atomic<bool    > go   { false };
            auto const no_slot0{ events_seen.spreads_without_slot.load( std::memory_order_relaxed ) };
            auto const a0{ allocations() };
            auto const cpu0{ process_cpu_ns() };
            events_seen.join_sum_ns.store( 0 ); events_seen.join_count.store( 0 ); events_seen.join_long.store( 0 );
            events_seen.sum_joins.store( true );
            clk::time_point t_go;
            {
                std::vector<std::thread> threads;
                for ( unsigned c{ 0 }; c < callers; ++c )
                    threads.emplace_back( [&, c]
                    {
                        auto & t{ per_thread    [ c ] };
                        auto & n{ per_thread_par[ c ] };
                        auto & o{ per_thread_off[ c ] };
                        auto & oa{ per_thread_offall[ c ] };
                        t.reserve( spreads );
                        n.reserve( spreads );
                        ready.fetch_add( 1, std::memory_order_release );
                        while ( !go.load( std::memory_order_acquire ) ) std::this_thread::yield();
                        for ( std::uint32_t i{ 0 }; i < spreads; ++i )
                        {
                            spread_participants who;
                            auto const c0{ thread_cpu_ns() };
                            auto const t0{ clk::now() };
                            shop.spread_the_sweat( participants, [w1_rounds, &who]( iterations_t const b, iterations_t const e ) noexcept { who.note(); for ( auto k{ b }; k < e; ++k ) spin_work( w1_rounds ); } );
                            t.push_back( to_ns( clk::now() - t0 ) );
                            n.push_back( who.count.load( std::memory_order_relaxed ) );
                            oa.push_back( std::max( 0.0, t.back() - ( thread_cpu_ns() - c0 ) ) );
                            if ( n.back() == 1 ) o.push_back( oa.back() );
                        }
                    } );
                while ( ready.load( std::memory_order_acquire ) != callers ) std::this_thread::yield();
                t_go = clk::now();
                go.store( true, std::memory_order_release );
                for ( auto & t : threads ) t.join();
            }
            auto const row_ns{ to_ns( clk::now() - t_go ) };
            events_seen.sum_joins.store( false );
            auto const cpu1{ process_cpu_ns() };
            auto const a1{ allocations() };
            std::vector<double> all, par;
            for ( auto const & t : per_thread     ) all.insert( all.end(), t.begin(), t.end() );
            for ( auto const & n : per_thread_par ) par.insert( par.end(), n.begin(), n.end() );
            std::vector<double> off;
            for ( auto const & o : per_thread_off ) off.insert( off.end(), o.begin(), o.end() );
            std::vector<double> alone_ns; // the time of the spreads that ran alone
            for ( unsigned c{ 0 }; c < callers; ++c )
                for ( std::size_t i{ 0 }; i < per_thread[ c ].size(); ++i )
                    if ( per_thread_par[ c ][ i ] == 1 ) alone_ns.push_back( per_thread[ c ][ i ] );
            auto const tail_alone{ [&] { if ( all.empty() ) return 0.0; auto v{ all }; std::ranges::sort( v ); auto const p99{ v[ ( v.size() * 99 ) / 100 ] }; std::size_t k{ 0 }, a{ 0 };
                for ( unsigned c{ 0 }; c < callers; ++c ) for ( std::size_t i{ 0 }; i < per_thread[ c ].size(); ++i ) if ( per_thread[ c ][ i ] >= p99 ) { ++k; a += per_thread_par[ c ][ i ] == 1; }
                return k ? static_cast<double>( a ) / static_cast<double>( k ) : 0.0; }() };
            auto const tail_off{ [&] { if ( all.empty() ) return 0.0; auto v{ all }; std::ranges::sort( v ); auto const p99{ v[ ( v.size() * 99 ) / 100 ] }; double w{ 0 }, o{ 0 };
                for ( unsigned c{ 0 }; c < callers; ++c ) for ( std::size_t i{ 0 }; i < per_thread[ c ].size(); ++i ) if ( per_thread[ c ][ i ] >= p99 ) { w += per_thread[ c ][ i ]; o += per_thread_offall[ c ][ i ]; }
                return w > 0 ? o / w : 0.0; }() };
            auto const alone{ std::ranges::count( par, 1.0 ) };
            auto const ps   { summarize( par ) };
            std::println( "concurrent [C callers={} spreads_per_caller={}] spread_{} spreads_per_ms={:.2f} participants_mean={:.2f} participants_p50={:.0f} participants_p90={:.0f} alone={:.3f} without_slot={} allocs_per_spread={:.3f} cpu_us_per_spread={:.1f} join_mean_ns={:.0f} join_long_per_k={:.1f} alone_{} alone_off_cpu_{} alone_share_of_slowest_percent={:.2f} off_cpu_share_of_slowest_percent={:.2f}",
                callers, spreads, fmt_summary( "ns", summarize( all ) ), static_cast<double>( all.size() ) * 1e6 / row_ns, ps.mean, ps.p50, ps.p90,
                static_cast<double>( alone ) / static_cast<double>( par.size() ),
                events_seen.available ? std::format( "{}", events_seen.spreads_without_slot.load( std::memory_order_relaxed ) - no_slot0 ) : std::string{ "n/a" },
                static_cast<double>( a1 - a0 ) / static_cast<double>( callers * spreads ),
                ( cpu1 - cpu0 ) / 1e3 / static_cast<double>( callers * spreads ),
                events_seen.join_count.load() ? static_cast<double>( events_seen.join_sum_ns.load() ) / static_cast<double>( events_seen.join_count.load() ) : 0.0,
                1e3 * static_cast<double>( events_seen.join_long.load() ) / static_cast<double>( callers * spreads ),
                fmt_summary( "ns", summarize( alone_ns ) ), fmt_summary( "ns", summarize( off ) ), tail_alone, tail_off );
            wait_until( [&] { return items( shop ) == 0; }, std::chrono::seconds{ 2 } );
        }
    }

    //--------------------------------------------------------------------------
    // wakes (F5): per fired item and per spread, the items the workers ran,
    // the returns from a worker's wait for work (where the shop's events can
    // be overridden), and the sleeps on and wakes by a semaphore (in a build
    // that counts them)
    //--------------------------------------------------------------------------
    struct wake_counts
    {
        std::uint64_t wait_returns, items_run, sleeps, wakes;

        static wake_counts now() noexcept
        {
#       if SWEATER_BENCH_SLEEPS
            auto const semaphores{ psi::thrd_lite::semaphore_stats_so_far() };
#       endif
            return
            {
                events_seen.worker_wakes.load( std::memory_order_relaxed ),
                events_seen.worker_items.load( std::memory_order_relaxed ),
#           if SWEATER_BENCH_SLEEPS
                semaphores.parks, semaphores.wakes
#           else
                0, 0
#           endif
            };
        }
        std::string per( wake_counts const & before, std::uint64_t const n, std::string_view const what ) const
        {
            auto const each{ [&]( std::uint64_t const after, std::uint64_t const start ) { return static_cast<double>( after - start ) / static_cast<double>( n ); } };
            auto line{ std::format( "wait_returns_per_{0}={1:.3f} items_run_per_{0}={2:.3f}", what, each( wait_returns, before.wait_returns ), each( items_run, before.items_run ) ) };
            if constexpr ( SWEATER_BENCH_SLEEPS )
                line += std::format( " sleeps_per_{0}={1:.3f} wakes_per_{0}={2:.3f}", what, each( sleeps, before.sleeps ), each( wakes, before.wakes ) );
            return line;
        }
    }; // struct wake_counts

    void bench_wakes( shop_t & shop, options const & opt )
    {
        if ( !events_seen.available ) { std::println( "wakes skipped (the shop's events cannot be overridden on this platform)" ); return; }
        auto const n{ opt.reps( 20'000 ) };
        std::atomic<std::uint32_t> done{ 0 };
        auto const work{ [&done]() noexcept { done.fetch_add( 1, std::memory_order_relaxed ); } };
        // A serial stream: each item fired once the previous one ran.
        {
            auto const before{ wake_counts::now() };
            for ( std::uint32_t i{ 0 }; i < n; ++i )
            {
                while ( !shop.fire_and_forget( work ) ) std::this_thread::yield();
                wait_until( [&] { return done.load( std::memory_order_acquire ) == i + 1; }, std::chrono::seconds{ 2 } );
            }
            std::println( "wakes [F5 serial_fire n={}] {}", n, wake_counts::now().per( before, n, "item" ) );
        }
        // A burst.
        {
            done.store( 0, std::memory_order_relaxed );
            auto const before{ wake_counts::now() };
            for ( std::uint32_t i{ 0 }; i < n; ++i ) while ( !shop.fire_and_forget( work ) ) std::this_thread::yield();
            wait_until( [&] { return done.load( std::memory_order_acquire ) == n; }, std::chrono::seconds{ 10 } );
            wait_until( [&] { return items( shop ) == 0; }, std::chrono::seconds{ 2 } );
            std::println( "wakes [F5 burst_fire n={}] {}", n, wake_counts::now().per( before, n, "item" ) );
        }
        // Small spreads on an idle pool: the queue entries (items) a spread
        // makes the workers run, and the sleeps and wake-ups it costs.
        {
            auto const participants{ static_cast<iterations_t>( participants_of( shop ) ) };
            auto const spreads{ opt.reps( 5'000 ) };
            auto const before{ wake_counts::now() };
            for ( std::uint32_t i{ 0 }; i < spreads; ++i )
            {
                shop.spread_the_sweat( participants, []( iterations_t const b, iterations_t const e ) noexcept { for ( auto k{ b }; k < e; ++k ) spin_work( 16 ); } );
                wait_until( [&] { return items( shop ) == 0; }, std::chrono::milliseconds{ 20 } );
            }
            std::println( "wakes [F5 small_spread spreads={}] {}", spreads, wake_counts::now().per( before, spreads, "spread" ) );
        }
    }

    //--------------------------------------------------------------------------
    // Background load: threads that spin at the default priority for the
    // whole run (the variant in which preemption tails show)
    //--------------------------------------------------------------------------
    // A new thread inherits SCHED_FIFO from its creator, and as many such
    // threads as CPUs would never let the run proceed.
    void use_default_priority() noexcept
    {
#   if !defined( _WIN32 )
        sched_param const parameters{};
        ::pthread_setschedparam( ::pthread_self(), SCHED_OTHER, &parameters );
#   endif
    }

    struct background_load
    {
        std::atomic<bool>        stop{ false };
        std::vector<std::thread> threads;
        explicit background_load( unsigned const n )
        {
            for ( unsigned i{ 0 }; i < n; ++i )
                threads.emplace_back( [this]
                {
                    use_default_priority();
                    std::uint64_t x{ 1 };
                    while ( !stop.load( std::memory_order_relaxed ) ) { for ( int k{ 0 }; k < 1000; ++k ) x = x * 6364136223846793005ULL + 1; escape( &x ); }
                } );
        }
        ~background_load() { stop.store( true, std::memory_order_relaxed ); for ( auto & t : threads ) t.join(); }
    }; // struct background_load

    options parse( int const argc, char const * const * const argv )
    {
        options o;
        for ( int i{ 1 }; i < argc; ++i )
        {
            std::string_view const a{ argv[ i ] };
            std::string_view v;
            // Stores what follows the key in v. False if the argument is another one or the value is empty.
            auto const value{ [&]( std::string_view const key ) { v = a.starts_with( key ) ? a.substr( key.size() ) : std::string_view{}; return !v.empty(); } };
            if      ( a == "--quick"                     ) o.quick      = true;
            else if ( value( "--only="            ) ) o.only       = std::string{ v };
            else if ( value( "--threads="         ) ) o.threads    = static_cast<unsigned>( std::strtoul( std::string{ v }.c_str(), nullptr, 10 ) );
            else if ( value( "--max-mb="          ) ) o.max_mb     = std::strtoull( std::string{ v }.c_str(), nullptr, 10 );
            else if ( value( "--reps-scale="      ) ) o.reps_scale = std::strtod( std::string{ v }.c_str(), nullptr );
            else if ( value( "--seed="            ) ) o.seed       = std::strtoull( std::string{ v }.c_str(), nullptr, 10 );
            else if ( value( "--background-load=" ) ) o.background = static_cast<unsigned>( std::strtoul( std::string{ v }.c_str(), nullptr, 10 ) );
            else if ( value( "--settle-us="       ) ) o.settle_us  = static_cast<unsigned>( std::strtoul( std::string{ v }.c_str(), nullptr, 10 ) );
            else if ( value( "--caller-spin="     ) ) o.caller_spin = std::strtol( std::string{ v }.c_str(), nullptr, 10 );
            else if ( value( "--loc-mb="          ) ) o.loc_mb     = std::string{ v };
            else if ( value( "--kernels="         ) ) o.kernels    = std::string{ v };
            else
            {
                std::println( stderr, "usage: {} [--quick] [--only=fire,small,large,nested,after_spreads,busy,locality,work,ramp,nested_work,after_short,freed,fire_busy,concurrent,wakes,locsweep,uneven,nested_widths] [--threads=N] [--max-mb=M] [--reps-scale=F] [--seed=S] [--background-load=N] [--settle-us=N] [--caller-spin=N] [--loc-mb=M,...] [--kernels=K,...]", argv[ 0 ] );
                std::exit( 2 );
            }
        }
        return o;
    }
} // anonymous namespace

int main( int const argc, char const * const * const argv )
{
    std::setvbuf( stdout, nullptr, _IONBF, 0 ); // a run that gets killed keeps the rows it printed
    auto opt{ parse( argc, argv ) };
    if ( !opt.seed ) opt.seed = static_cast<std::uint64_t>( clk::now().time_since_epoch().count() );

    shop_t shop;
    if ( opt.threads ) shop.set_max_allowed_threads( static_cast<decltype( shop.number_of_workers() )>( opt.threads ) );
#if PSI_SWEATER_SPIN_BEFORE_SUSPENSION && PSI_SWEATER_USE_CALLER_THREAD
    if ( opt.caller_spin >= 0 ) shop_t::caller_spin_count = static_cast<std::uint32_t>( opt.caller_spin );
#endif
    auto const participants{ static_cast<iterations_t>( shop.number_of_workers() ) };
    calibrate();
    background_load const load{ opt.background };

    constexpr char const * mechanisms[]{ "barrier-chunks", "chunks-or-shared-when-busy", "shared-spread", "stack-slots-invites", "single-requeued-entry", "registry", "slots-tickets-invites", "slots-tickets-invites-nesting" };
    std::println( "sweater_spread_bench revision={} mechanism={} participants={} hardware_threads={} quick={} seed={} background_load={} spin_ns_per_round={:.4f} spin_20us_measured_ns={:.0f} events={} semaphore_counts={}",
        SWEATER_BENCH_REVISION, mechanisms[ SWEATER_BENCH_SPREAD_MECHANISM ], participants, std::thread::hardware_concurrency(), opt.quick, opt.seed, opt.background, g_ns_per_round, check_20us(), events_seen.available, bool{ SWEATER_BENCH_SLEEPS } );

    struct scenario { char const * name; void ( * run )( shop_t &, options const & ); };
    std::vector<scenario> scenarios
    {
        { "fire"         , bench_fire },
        { "small"        , []( shop_t & s, options const & o ) { bench_spread_noop( s, "small", static_cast<iterations_t>( s.number_of_workers() ), o.reps( 20'000 ) ); bench_spread_noop( s, "small", 1024, o.reps( 20'000 ) ); } },
        { "large"        , []( shop_t & s, options const & o ) { bench_spread_noop( s, "large", 10'000'000, o.reps( 200 ) ); } },
        { "nested"       , bench_nested },
        { "after_spreads", bench_after_spreads },
        { "busy"         , bench_busy },
        { "locality"     , bench_locality },
        { "work"         , bench_work },
        { "ramp"         , bench_ramp },
        { "nested_work"  , bench_nested_work },
        { "after_short"  , bench_after_short },
        { "freed"        , bench_freed },
        { "fire_busy"    , bench_fire_busy },
        { "concurrent"   , bench_concurrent },
        { "wakes"        , bench_wakes },
        { "locsweep"     , bench_locsweep },
        { "uneven"       , bench_uneven },
        { "nested_widths", bench_nested_widths },
    };
    std::mt19937_64 order{ opt.seed };
    std::ranges::shuffle( scenarios, order );
    for ( auto const & s : scenarios )
        if ( opt.wants( s.name ) )
            s.run( shop, opt );
    return 0;
}
