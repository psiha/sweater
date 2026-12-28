//==============================================================================
// The coroutine side of the generic pool: shop::schedule() moves the awaiting
// coroutine onto one of the pool's workers, shop::spread_async() resumes it
// once the iterations of a spread are done, and shop::when_all() once all of
// its children have returned, all without an allocation.
//==============================================================================

#include <psi/sweater/impls/generic.hpp>

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

// Every allocation of the process is counted, so that a test can tell that a
// stretch of work allocated nothing. Not under a sanitizer, which brings its
// own operator new.
#if defined( __SANITIZE_THREAD__ ) || defined( __SANITIZE_ADDRESS__ )
#   define SWEATER_TEST_COUNTS_ALLOCATIONS 0
#elif defined( __has_feature )
#   if __has_feature( thread_sanitizer ) || __has_feature( address_sanitizer )
#       define SWEATER_TEST_COUNTS_ALLOCATIONS 0
#   endif
#endif
#ifndef SWEATER_TEST_COUNTS_ALLOCATIONS
#   define SWEATER_TEST_COUNTS_ALLOCATIONS 1
#endif

namespace
{
    std::atomic<std::uint64_t> allocations{ 0 };

    // The queue of a pool allocates a block when it holds more items than ever
    // before. How many a coroutine's children take at once varies, so that can
    // happen after the warm-up. Far fewer than the awaits that a test counts.
    constexpr std::uint64_t queue_blocks{ 100 };
} // anonymous namespace

#if SWEATER_TEST_COUNTS_ALLOCATIONS

// GCC pairs a replaced operator delete that calls free() with the operator new
// that it sees inlined at the call site (the tests' factory), and reports a
// mismatch although both are the replacements below.
#if defined( __GNUC__ ) && !defined( __clang__ )
#   pragma GCC diagnostic push
#   pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
void * operator new( std::size_t const size )
{
    allocations.fetch_add( 1, std::memory_order_relaxed );
    if ( auto const p{ std::malloc( size ? size : 1 ) } )
        return p;
    throw std::bad_alloc{};
}
void * operator new( std::size_t const size, std::nothrow_t const & ) noexcept
{
    allocations.fetch_add( 1, std::memory_order_relaxed );
    return std::malloc( size ? size : 1 );
}
void operator delete( void * const p                       ) noexcept { std::free( p ); }
void operator delete( void * const p, std::size_t          ) noexcept { std::free( p ); }
void operator delete( void * const p, std::nothrow_t const & ) noexcept { std::free( p ); }
#if defined( __GNUC__ ) && !defined( __clang__ )
#   pragma GCC diagnostic pop
#endif
#endif // SWEATER_TEST_COUNTS_ALLOCATIONS

//------------------------------------------------------------------------------
namespace psi::sweater::generic
{
//------------------------------------------------------------------------------

namespace
{
    // A coroutine that starts at once and that nobody awaits: the test waits
    // on a flag that the coroutine sets at its end.
    using test::detached;

    struct outcome
    {
        std::thread::id   before;
        std::thread::id   after ;
        std::atomic<bool> done{ false };

        void wait() const noexcept
        {
            while ( !done.load( std::memory_order_acquire ) )
                done.wait( false, std::memory_order_acquire );
        }
    };

    // Hops onto the pool `hops` times and records the thread it started and
    // ended on. The thread is read again after every hop, never kept from
    // before one.
    detached hop( shop & pool, std::uint32_t const hops, outcome & result )
    {
        result.before = std::this_thread::get_id();
        for ( std::uint32_t hop{ 0 }; hop < hops; ++hop )
            co_await pool.schedule();
        result.after = std::this_thread::get_id();
        result.done.store( true, std::memory_order_release );
        result.done.notify_one();
    }

    bool settles( shop const & pool )
    {
        for ( int tries{ 0 }; tries < 5000; ++tries )
        {
            if ( pool.number_of_items() == 0 )
                return true;
            std::this_thread::sleep_for( std::chrono::milliseconds{ 1 } );
        }
        return false;
    }
} // anonymous namespace

TEST( Schedule, ResumesTheCoroutineOnAWorker )
{
    shop pool;
    if ( pool.number_of_workers() < 2 )
        GTEST_SKIP() << "the pool has no worker besides the calling thread";
    outcome result;
    hop( pool, 1, result );
    result.wait();
    EXPECT_EQ( result.before, std::this_thread::get_id() );
    EXPECT_NE( result.after , std::this_thread::get_id() );
    EXPECT_TRUE( settles( pool ) );
}

// A hop queues an item that holds the coroutine handle and nothing else, so,
// once the queues have their blocks, hopping allocates nothing. Every hop
// returns to the worker's loop before the next one starts, so a long chain of
// hops does not grow any stack either.
TEST( Schedule, HopsAllocateNothing )
{
    if ( !SWEATER_TEST_COUNTS_ALLOCATIONS )
        GTEST_SKIP() << "allocations are not counted under a sanitizer";
    shop pool;
    if ( pool.number_of_workers() < 2 )
        GTEST_SKIP() << "the pool has no worker besides the calling thread";
    {
        outcome warm_up;
        hop( pool, 20'000, warm_up );
        warm_up.wait();
    }
    ASSERT_TRUE( settles( pool ) );
    outcome result;
    auto const frame_and_more{ allocations.load( std::memory_order_relaxed ) };
    hop( pool, 100'000, result ); // allocates the coroutine's frame, and nothing for the hops
    result.wait();
    auto const allocated{ allocations.load( std::memory_order_relaxed ) - frame_and_more };
    EXPECT_EQ( allocated, 1U );
    EXPECT_TRUE( settles( pool ) );
}

// With a parallelism of one, too, there is a worker for the coroutine.
TEST( Schedule, MovesToTheWorkerOfAParallelismOfOne )
{
    shop pool;
    pool.set_max_allowed_threads( 1 );
    outcome result;
    hop( pool, 3, result );
    result.wait();
    EXPECT_NE( result.after, std::this_thread::get_id() );
    EXPECT_TRUE( settles( pool ) );
}

// Many coroutines hopping at once, from several threads: every hop resumes
// its coroutine exactly once (a lost or doubled resume hangs or crashes).
// Fewer hops under a sanitizer: every worker fires into the queue of the same
// worker, whose spin lock the sanitizer makes very slow to pass around.
TEST( Schedule, ManyCoroutinesHopConcurrently )
{
    shop pool;
    constexpr std::uint32_t hops{ SWEATER_TEST_COUNTS_ALLOCATIONS ? 2'000 : 50 };
    constexpr int coroutines{ 64 };
    outcome results[ coroutines ];
    std::thread starters[ 4 ];
    for ( int t{ 0 }; t < 4; ++t )
        starters[ t ] = std::thread{ [ & , t ] { for ( int c{ t }; c < coroutines; c += 4 ) hop( pool, hops, results[ c ] ); } };
    for ( auto & starter : starters )
        starter.join();
    for ( auto & result : results )
        result.wait();
    EXPECT_TRUE( settles( pool ) );
}

namespace
{
    // Awaits a spread over `hits` (each iteration adds one to its element)
    // and then sums the elements, without atomics: the sum is right only if
    // every piece happened before the resumption.
    detached await_spread( shop & pool, std::vector<std::uint32_t> & hits, std::uint64_t & sum, outcome & result )
    {
        result.before = std::this_thread::get_id();
        co_await pool.spread_async( static_cast<shop::iterations_t>( hits.size() ), [ & ]( shop::iterations_t const begin, shop::iterations_t const end ) noexcept
        {
            for ( auto i{ begin }; i < end; ++i )
                ++hits[ i ];
        } );
        sum = 0;
        for ( auto const hit : hits )
            sum += hit;
        result.after = std::this_thread::get_id();
        result.done.store( true, std::memory_order_release );
        result.done.notify_one();
    }

    // Spreads nested `depth` levels deep with blocking spreads, `width` wide,
    // counting the leaves.
    void nested_blocking( shop & pool, unsigned const depth, unsigned const width, std::atomic<std::uint64_t> & leaves ) noexcept
    {
        if ( !depth )
        {
            leaves.fetch_add( 1, std::memory_order_relaxed );
            return;
        }
        pool.spread_the_sweat( width, [ & ]( shop::iterations_t const begin, shop::iterations_t const end ) noexcept
        {
            for ( auto i{ begin }; i < end; ++i )
                nested_blocking( pool, depth - 1, width, leaves );
        } );
    }

    // Hops onto the pool and awaits a spread there, twice, each piece of
    // which spreads `depth` levels deep with blocking spreads.
    detached on_the_pool( shop & pool, unsigned const depth, std::atomic<std::uint64_t> & leaves, outcome & result )
    {
        co_await pool.schedule();
        for ( int round{ 0 }; round < 2; ++round )
        {
            co_await pool.spread_async( 8, [ & ]( shop::iterations_t const begin, shop::iterations_t const end ) noexcept
            {
                for ( auto i{ begin }; i < end; ++i )
                    nested_blocking( pool, depth, 4, leaves );
            } );
        }
        result.done.store( true, std::memory_order_release );
        result.done.notify_one();
    }
} // anonymous namespace

TEST( SpreadAsync, RunsEveryIterationOnceBeforeTheCoroutineGoesOn )
{
    shop pool;
    for ( std::uint32_t const iterations : { 1U, 2U, 3U, 7U, 64U, 1'000U, 100'000U } )
    {
        for ( int repeat{ 0 }; repeat < 50; ++repeat )
        {
            std::vector<std::uint32_t> hits( iterations, 0 );
            std::uint64_t sum{ 0 };
            outcome result;
            await_spread( pool, hits, sum, result );
            result.wait();
            ASSERT_EQ( sum, iterations );
            for ( auto const hit : hits )
                ASSERT_EQ( hit, 1U );
        }
    }
    EXPECT_TRUE( settles( pool ) );
}

TEST( SpreadAsync, AwaitingASpreadAllocatesNothing )
{
    if ( !SWEATER_TEST_COUNTS_ALLOCATIONS )
        GTEST_SKIP() << "allocations are not counted under a sanitizer";
    shop pool;
    std::vector<std::uint32_t> hits( 4'096, 0 );
    std::uint64_t sum{ 0 };
    for ( int warm_up{ 0 }; warm_up < 200; ++warm_up )
    {
        outcome result;
        await_spread( pool, hits, sum, result );
        result.wait();
    }
    ASSERT_TRUE( settles( pool ) );
    auto const before{ allocations.load( std::memory_order_relaxed ) };
    constexpr int spreads{ 1'000 };
    for ( int spread{ 0 }; spread < spreads; ++spread )
    {
        outcome result;
        await_spread( pool, hits, sum, result ); // the coroutine's frame, nothing for the spread
        result.wait();
    }
    EXPECT_LE( allocations.load( std::memory_order_relaxed ) - before, spreads + queue_blocks );
}

// An awaited spread is not idle work: not while a worker still runs a chunk of
// it, and not while the coroutine that this worker then resumes runs.
TEST( SpreadAsync, IsCountedUntilTheResumedCoroutineReturns )
{
    shop pool;
    if ( pool.number_of_workers() < 2 )
        GTEST_SKIP() << "the pool has no worker besides the calling thread";
    ASSERT_TRUE( detail::wait_until_idle( std::chrono::seconds{ 30 } ) );

    auto const caller{ std::this_thread::get_id() };
    std::atomic<bool> joined       { false };
    std::atomic<bool> end_chunk    { false };
    std::atomic<bool> resumed      { false };
    std::atomic<bool> end_coroutine{ false };
    std::atomic<bool> ended        { false };
    auto const await_spread_and_wait{ [ & ]() -> detached // outlives the coroutine, which uses its captures
    {
        co_await pool.spread_async( 2, [ & ]( std::uint32_t, std::uint32_t ) noexcept
        {
            if ( std::this_thread::get_id() == caller )
                test::wait_for( [ & ] { return joined.load(); } );
            else
            {
                joined = true;
                test::wait_for( [ & ] { return end_chunk.load(); } );
            }
        } );
        resumed = true;
        test::wait_for( [ & ] { return end_coroutine.load(); } );
        ended = true;
    } };
    await_spread_and_wait();
    // The awaiting thread is back here, the worker is in its chunk.
    EXPECT_TRUE ( test::wait_for( [ & ] { return joined.load(); } ) );
    EXPECT_FALSE( detail::wait_until_idle( std::chrono::milliseconds{ 50 } ) ) << "in the spread";
    end_chunk = true;
    EXPECT_TRUE ( test::wait_for( [ & ] { return resumed.load(); } ) );
    EXPECT_FALSE( detail::wait_until_idle( std::chrono::milliseconds{ 50 } ) ) << "in the resumed coroutine";
    end_coroutine = true;
    EXPECT_TRUE ( test::wait_for( [ & ] { return ended.load(); } ) );
    EXPECT_TRUE ( detail::wait_until_idle( std::chrono::seconds{ 30 } ) );
}

TEST( SpreadAsync, RunsOnTheCallerWithAParallelismOfOne )
{
    shop pool;
    pool.set_max_allowed_threads( 1 );
    if ( test::worker_threads( pool ) )
        GTEST_SKIP() << "the one thread is a worker that takes part in spreads (PSI_SWEATER_USE_CALLER_THREAD)";
    std::vector<std::uint32_t> hits( 1'000, 0 );
    std::uint64_t sum{ 0 };
    outcome result;
    await_spread( pool, hits, sum, result );
    ASSERT_TRUE( result.done.load( std::memory_order_acquire ) );
    EXPECT_EQ( result.after, std::this_thread::get_id() );
    EXPECT_EQ( sum, 1'000U );
}

// More coroutines than the pool has threads, each on a worker, each awaiting
// spreads whose pieces spread four levels deep (deeper than a worker has
// slots of its own) with blocking spreads: the pool is full all the time. An
// awaiting coroutine holds no thread, and a blocking spread runs its pieces
// itself when nobody joins, so all of them complete.
TEST( SpreadAsync, CoroutinesOnAFullPoolAwaitDeeplyNestedSpreads )
{
    shop pool;
    constexpr unsigned depth{ 5 };
    auto const coroutines{ 4u * ( static_cast<unsigned>( pool.number_of_workers() ) + 1 ) };
    std::vector<outcome> results( coroutines );
    std::atomic<std::uint64_t> leaves{ 0 };
    for ( auto & result : results )
        on_the_pool( pool, depth, leaves, result );
    for ( auto & result : results )
        result.wait();
    EXPECT_EQ( leaves.load(), static_cast<std::uint64_t>( coroutines ) * 2 * 8 * 4 * 4 * 4 * 4 * 4 );
    EXPECT_TRUE( settles( pool ) );
}

// Spreads awaited from many threads at once, outside the pool and on it, take
// the shared slots together with blocking spreads from outside: every
// iteration runs once and every coroutine resumes once.
TEST( SpreadAsync, AwaitedAndBlockingSpreadsFromManyThreadsMix )
{
    shop pool;
    constexpr int threads{ 8 };
    constexpr int rounds { 200 };
    std::atomic<bool> failed{ false };
    std::thread callers[ threads ];
    for ( int t{ 0 }; t < threads; ++t )
    {
        callers[ t ] = std::thread{ [ &, t ]
        {
            std::vector<std::uint32_t> hits( 257u + 31u * static_cast<unsigned>( t ), 0 );
            for ( int round{ 0 }; round < rounds; ++round )
            {
                std::ranges::fill( hits, 0U );
                if ( ( round + t ) % 3 )
                {
                    std::uint64_t sum{ 0 };
                    outcome result;
                    await_spread( pool, hits, sum, result );
                    result.wait();
                    if ( sum != hits.size() )
                        failed = true;
                }
                else
                {
                    pool.spread_the_sweat( static_cast<shop::iterations_t>( hits.size() ), [ & ]( shop::iterations_t const begin, shop::iterations_t const end ) noexcept
                    {
                        for ( auto i{ begin }; i < end; ++i )
                            ++hits[ i ];
                    } );
                }
                for ( auto const hit : hits )
                    if ( hit != 1 )
                        failed = true;
            }
        } };
    }
    for ( auto & caller : callers )
        caller.join();
    EXPECT_FALSE( failed.load() );
    EXPECT_TRUE( settles( pool ) );
}

namespace
{
    // A child that, above the leaves, starts a coroutine that awaits when_all()
    // over three children one level deeper, and waits for it.
    struct nested_child
    {
        void operator()() const noexcept;

        shop                       & pool  ;
        std::atomic<std::uint64_t> & leaves;
        unsigned                     depth ;
    }; // struct nested_child

    detached nested_when_all( shop & pool, std::atomic<std::uint64_t> & leaves, unsigned const depth, outcome & result )
    {
        nested_child const child{ pool, leaves, depth };
        co_await pool.when_all( child, child, child );
        result.done.store( true, std::memory_order_release );
        result.done.notify_one();
    }

    void nested_child::operator()() const noexcept
    {
        if ( depth == 0 )
        {
            leaves.fetch_add( 1, std::memory_order_relaxed );
            return;
        }
        outcome inner;
        nested_when_all( pool, leaves, depth - 1, inner );
        inner.wait();
    }

    // Awaits when_all() over children that cannot throw and return values.
    detached await_sum( shop & pool, std::uint64_t & sum, outcome & result )
    {
        auto const [ a, b, c, d ]{ co_await pool.when_all( []() noexcept { return 1; }, []() noexcept { return 2; }, []() noexcept { return 3; }, []() noexcept { return 4; } ) };
        sum = static_cast<std::uint64_t>( a + b + c + d );
        result.done.store( true, std::memory_order_release );
        result.done.notify_one();
    }
} // anonymous namespace

// Children that await when_all() of their own, four levels deep, from several
// coroutines at once: every leaf runs once.
TEST( WhenAll, NestsInsideItsChildren )
{
    shop pool;
    constexpr unsigned depth{ 4 };
    constexpr int      roots{ 4 };
    std::atomic<std::uint64_t> leaves{ 0 };
    outcome results[ roots ];
    for ( auto & result : results )
    {
        nested_when_all( pool, leaves, depth, result );
    }
    for ( auto & result : results )
    {
        result.wait();
    }
    EXPECT_EQ( leaves.load(), std::uint64_t{ roots } * 3 * 3 * 3 * 3 * 3 );
    EXPECT_TRUE( settles( pool ) );
}

TEST( WhenAll, AwaitingAllocatesNothing )
{
    if ( !SWEATER_TEST_COUNTS_ALLOCATIONS )
    {
        GTEST_SKIP() << "allocations are not counted under a sanitizer";
    }
    shop pool;
    std::uint64_t sum{ 0 };
    for ( int warm_up{ 0 }; warm_up < 200; ++warm_up )
    {
        outcome result;
        await_sum( pool, sum, result );
        result.wait();
    }
    ASSERT_TRUE( settles( pool ) );
    auto const before{ allocations.load( std::memory_order_relaxed ) };
    constexpr int awaits{ 1'000 };
    for ( int await{ 0 }; await < awaits; ++await )
    {
        outcome result;
        await_sum( pool, sum, result ); // the coroutine's frame, nothing for the children
        result.wait();
        ASSERT_EQ( sum, 10U );
    }
    EXPECT_LE( allocations.load( std::memory_order_relaxed ) - before, awaits + queue_blocks );
}

TEST( WhenAll, RunsOnTheCallerWithAParallelismOfOne )
{
    shop pool;
    pool.set_max_allowed_threads( 1 );
    if ( test::worker_threads( pool ) )
        GTEST_SKIP() << "the one thread is a worker that takes part in spreads (PSI_SWEATER_USE_CALLER_THREAD)";
    std::uint64_t sum{ 0 };
    outcome result;
    await_sum( pool, sum, result );
    ASSERT_TRUE( result.done.load( std::memory_order_acquire ) );
    EXPECT_EQ( sum, 10U );
}

//------------------------------------------------------------------------------
} // namespace psi::sweater::generic
//------------------------------------------------------------------------------
