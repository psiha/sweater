//==============================================================================
// The C++ samples of README.md and of the files in docs/, in their order. Each
// one stands here line for line as it does in the text, so that it compiles and
// does what the text says. Change both together.
//
// The samples run on the shop that the build selects. The libuv shop refuses
// fired work here, because it has no loop, and skips those samples: the functions
// that hold them are templates.
//==============================================================================

// README.md, "Quick start"
#include <psi/sweater/sweater.hpp>

// docs/guide.md
#include <psi/sweater/bulk_scheduler.hpp>
#include <psi/sweater/interleave.hpp>
#include <psi/sweater/spread_chunked.hpp>
#include <psi/sweater/spread_each.hpp>
#include <psi/sweater/threading/monitor.hpp>
#if PSI_SWEATER_HAS_OUTCOME
#include <psi/sweater/outcome_tasks.hpp>
#endif

// docs/threading.md
#include <psi/sweater/threading/barrier.hpp>
#include <psi/sweater/threading/cpp/spin_lock.hpp>
#include <psi/sweater/threading/futex_rw_mutex.hpp>
#include <psi/sweater/threading/future.hpp>
#include <psi/sweater/threading/mutex.hpp>
#include <psi/sweater/threading/robust_mutex.hpp>
#include <psi/sweater/threading/rrw_mutex.hpp>
#include <psi/sweater/threading/semaphore.hpp>
#include <psi/sweater/threading/thread.hpp>
#include <psi/sweater/threading/with_lock.hpp>

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <numeric>
#include <semaphore>
#include <shared_mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#if PSI_SWEATER_CPU_SHARING && ( defined( __linux__ ) || defined( __APPLE__ ) )
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
//------------------------------------------------------------------------------
namespace
{
//------------------------------------------------------------------------------

//==============================================================================
// README.md
//==============================================================================

TEST( Readme, ALoop )
{
    psi::sweater::shop pool;
    std::vector<float> values( 1'000'000, 2.0f );

    // Returns when every iteration has run.
    pool.spread_the_sweat( static_cast<std::uint32_t>( values.size() ), [ & ]( std::uint32_t const begin, std::uint32_t const end ) noexcept
    {
        for ( auto i{ begin }; i < end; ++i )
            values[ i ] *= values[ i ];
    } );

    EXPECT_EQ( std::accumulate( values.begin(), values.end(), 0.0 ), 4e6 );
}

//==============================================================================
// docs/guide.md
//==============================================================================

TEST( Guide, ALoopWhoseWorkThrows )
{
    psi::sweater::shop pool;
    std::vector<std::string> const files( 100, "name" );
    std::atomic<unsigned> loaded{ 0 };
    auto const load{ [ & ]( std::string const & name ) { if ( loaded++ == 7 ) throw std::runtime_error{ name }; } };
    std::string report;

    try
    {
        psi::sweater::spread_each( pool, static_cast<std::uint32_t>( files.size() ), [ & ]( std::uint32_t const i ) { load( files[ i ] ); } );
    }
    catch ( std::exception const & e ) // the first exception, after every file was tried
    {
        report = e.what();
    }

    EXPECT_EQ( loaded, 100U  );
    EXPECT_EQ( report, "name" );
}

struct request { int id; };
thread_local request const * current_request{ nullptr };

TEST( Guide, ThePartScope )
{
    psi::sweater::shop pool;
    request const mine{ 42 };
    current_request = &mine;
    std::uint32_t const count{ 1000 };
    std::atomic<int> sum{ 0 };
    auto const handle{ [ & ]( std::uint32_t ) noexcept { sum += current_request->id; } };

    // current_request is a thread_local pointer that handle() reads.
    psi::sweater::spread_each( pool, count, handle, [ callers = current_request ]( auto const & run ) noexcept
    {
        auto const previous{ std::exchange( current_request, callers ) };
        run();
        current_request = previous;
    } );

    EXPECT_EQ( sum, 42000 );
    EXPECT_EQ( current_request, &mine );
    current_request = nullptr;
}

// The calls that the text names without a sample.
TEST( Guide, OtherFormsOfLoops )
{
    psi::sweater::shop pool;
    std::atomic<unsigned> sum{ 0 };
    psi::sweater::bulk_scheduler{ pool }.bulk( 1000U, [ & ]( auto ) noexcept { ++sum; } );
    EXPECT_EQ( sum, 1000U );
    psi::sweater::spread_chunked( pool, [ & ]( auto const begin, auto const end ) noexcept { sum += static_cast<unsigned>( end - begin ); }, 1000U );
    EXPECT_EQ( sum, 2000U );
}

template <typename Shop>
void single_items( Shop & pool )
{
    {
        std::atomic<unsigned> written{ 0 };
        auto const write_log{ [ & ]() noexcept { ++written; } };

        if ( !pool.fire_and_forget( [ & ]() noexcept { write_log(); } ) )
            write_log(); // the pool did not take it, for example because there is no memory

        EXPECT_TRUE( psi::sweater::wait_until_idle() );
        EXPECT_EQ( written, 1U );
    }
    if constexpr ( !requires { pool.loop(); } ) // not on the libuv shop
    {
        auto answer{ pool.dispatch( [] { return 42; } ) }; // a std::future<int>
        EXPECT_EQ( answer.get(), 42 );

        auto one{ pool.dispatch_lite( [] { return 1; } ) }; // a thrd_lite::future<int>

        psi::thrd_lite::result_slot<int> slot; // on the stack: its destructor waits for the result
        pool.dispatch_lite( slot, [] { return 2; } );

        auto const three{ one.get() + slot.get() };
        EXPECT_EQ( three, 3 );
    }
}

TEST( Guide, SingleItems )
{
    psi::sweater::shop pool;
    single_items( pool );
}

std::atomic<unsigned> beats{ 0 };
void send_heartbeat() noexcept { ++beats; }

class heartbeat
{
public:
    explicit heartbeat( std::chrono::milliseconds const interval )
        : interval_{ interval }, task_{ *psi::sweater::shop::start_long_task( [ this ]( std::stop_token const stop ) noexcept { run( stop ); } ) } {}

private:
    void run( std::stop_token const stop ) noexcept
    {
        // Runs on the thread that asks for the stop. change() notifies under the lock,
        // so the wait below cannot miss it.
        std::stop_callback const wake{ stop, [ this ]() noexcept { stopping_.change( []() noexcept {} ); } };
        for ( ; ; )
        {
            send_heartbeat();
            psi::thrd_lite::monitor::lock_t lock{ stopping_ };
            if ( stopping_.wait_for( lock, interval_, [ & ]() noexcept { return stop.stop_requested(); } ) )
                return;
        }
    }

    std::chrono::milliseconds const interval_;
    psi::thrd_lite::monitor         stopping_;
    psi::sweater::long_task         task_    ; // last: it ends before the members it uses are destroyed
};

TEST( Guide, ALongTask )
{
    {
        heartbeat const fast{ std::chrono::milliseconds{ 1 } };
        EXPECT_TRUE( psi::sweater::test::wait_for( [] { return beats >= 3; } ) );
        heartbeat const slow{ std::chrono::hours{ 1 } }; // the stop must not wait for the interval
        EXPECT_TRUE( psi::sweater::test::wait_for( [] { return beats >= 4; } ) );
    }
    auto const at_the_end{ beats.load() };
    std::this_thread::sleep_for( std::chrono::milliseconds{ 5 } );
    EXPECT_EQ( beats, at_the_end );
}

TEST( Guide, ALongTaskThatMayFailToStart )
{
    std::atomic<bool> ran{ false };
    auto const work{ [ & ]() noexcept { ran = true; } };
    psi::sweater::long_task task;

    if ( auto started{ psi::sweater::shop::start_long_task( work ) }; std::move( started ) )
        task = *std::move( started );
    else
        work(); // the system has no thread for it

    task.wait();
    EXPECT_TRUE( ran );
}

using task = psi::sweater::test::detached;

task sum_of_squares( psi::sweater::shop & pool, std::vector<float> & values, float & sum, std::binary_semaphore & done )
{
    co_await pool.schedule(); // from here on a worker runs the coroutine

    auto const size{ static_cast<std::uint32_t>( values.size() ) };
    co_await pool.spread_async( size, [ & ]( std::uint32_t const begin, std::uint32_t const end ) noexcept
    {
        for ( auto i{ begin }; i < end; ++i )
            values[ i ] *= values[ i ];
    } );

    auto const middle{ values.begin() + size / 2 };
    auto const [ first, second ]{ co_await pool.when_all
    (
        [ & ] { return std::accumulate( values.begin(), middle, 0.0f ); },
        [ & ] { return std::accumulate( middle, values.end(), 0.0f ); }
    ) };
    sum = first + second;
    done.release();
}

TEST( Guide, ACoroutine )
{
    psi::sweater::shop pool;
    std::vector<float> values( 1000, 2.0f );
    float sum{ 0 };
    std::binary_semaphore done{ 0 };
    sum_of_squares( pool, values, sum, done );
    done.acquire();
    EXPECT_EQ( sum, 4000 );
}

#if PSI_SWEATER_HAS_OUTCOME
namespace outcome = psi::thrd_lite::detail::outcome_ns;

psi::sweater::outcome_awaitables::lazy<outcome::result<int>> answer( psi::sweater::shop & pool )
{
    co_await pool.schedule();
    co_return 42;
}

template <typename Shop>
void an_outcome_task( Shop & pool )
{
    if constexpr ( !requires { pool.loop(); } ) // not on the libuv shop
    {
        auto const result{ psi::sweater::block_on( pool, answer( pool ) ) };
        EXPECT_EQ( result.value(), 42 );
    }
    else
    {
        (void)&answer;
    }
}

TEST( Guide, AnOutcomeTask )
{
    psi::sweater::shop pool;
    an_outcome_task( pool );
}
#endif // PSI_SWEATER_HAS_OUTCOME

TEST( Guide, InterleavedLookups )
{
    std::vector<std::uint32_t> sorted( 100'000 );
    std::iota( sorted.begin(), sorted.end(), 0U );
    std::vector<std::uint32_t> keys{ 0, 1, 77'777, 99'999, 3, 50'000 };
    std::vector<std::uint32_t> found( keys.size() );

    // The largest element that is not above the key, for every key; sorted[ 0 ] is not above any.
    psi::sweater::interleave<16>( keys.size(), [ & ]( psi::sweater::interleaver & il, std::size_t const i ) -> psi::sweater::interleave_task
    {
        auto first { sorted.data() };
        auto length{ sorted.size() };
        while ( length > 1 )
        {
            auto const half{ length / 2 };
            co_await il.prefetch( &first[ half ] ); // the other lookups run while the line arrives
            first   = ( first[ half ] <= keys[ i ] ) ? first + half : first;
            length -= half;
        }
        found[ i ] = *first;
    } );

    EXPECT_EQ( found, keys );
}

//==============================================================================
// docs/threading.md
//==============================================================================

TEST( Threading, AMonitor )
{
    struct job { int number; };

    psi::thrd_lite::monitor jobs_changed;
    std::deque<job>         jobs;

    psi::thrd_lite::thread producer;
    producer = [ & ]() noexcept
    {
        jobs_changed.change( [ & ] { jobs.push_back( { 7 } ); } ); // changes under the lock and wakes the waiters
    };

    psi::thrd_lite::monitor::lock_t lock{ jobs_changed };
    jobs_changed.wait( lock, [ & ] { return !jobs.empty(); } );
    auto const next{ jobs.front() };
    jobs.pop_front();
    lock.unlock();

    producer.join();
    EXPECT_EQ( next.number, 7 );
}

class table
{
public:
    int  read (                 ) const { psi::thrd_lite::ro_lock const lock{ mutex_ }; return value_; }
    void write( int const value )       { psi::thrd_lite::rw_lock const lock{ mutex_ }; value_ = value; }

private:
    mutable psi::thrd_lite::rw_mutex mutex_;
    int                              value_{ 0 };
};

TEST( Threading, WithLock )
{
    psi::thrd_lite::mutex     mutex;
    psi::thrd_lite::spin_lock spin_lock;
    EXPECT_EQ( psi::thrd_lite::with_lock( mutex    , []( int const i ) noexcept { return i + 1; }, 41 ), 42 );
    EXPECT_EQ( psi::thrd_lite::with_lock( spin_lock, []() noexcept { return 7; } ), 7 );
}

TEST( Threading, ASemaphore )
{
    psi::thrd_lite::semaphore events;
    events.signal( 2 );
    events.wait();
    EXPECT_TRUE ( events.try_wait() );
    EXPECT_FALSE( events.try_wait() );
}

TEST( Threading, AReaderWriterLock )
{
    table t;
    t.write( 3 );
    EXPECT_EQ( t.read(), 3 );
}

TEST( Threading, ABarrier )
{
    std::atomic<unsigned> ready{ 0 };
    std::vector<psi::thrd_lite::thread> threads( 3 );

    psi::thrd_lite::barrier all_ready{ 3 };
    for ( auto & thread : threads )
        thread = [ & ]() noexcept { ++ready; all_ready.arrive(); };
    all_ready.wait(); // one thread waits, once

    EXPECT_EQ( ready, 3U );
    for ( auto & thread : threads )
        thread.join();
}

#if PSI_THRD_LITE_HAS_SHARED_FUTEX
struct shared_counter
{
    psi::thrd_lite::basic_futex_rw_mutex<psi::thrd_lite::sharing::process_shared> mutex;
    std::uint64_t                                                                 value{ 0 };
};

TEST( Threading, ALockInSharedMemory )
{
    alignas( shared_counter ) std::byte segment[ sizeof( shared_counter ) ];
    void * const memory{ segment };

    // One process creates the object, before the others use it.
    auto & counter{ *std::construct_at( static_cast<shared_counter *>( memory ) ) };

    // Every process, at whatever address it maps the memory:
    {
        std::unique_lock const lock{ counter.mutex };
        ++counter.value;
    }
    {
        std::shared_lock const lock{ counter.mutex };
        EXPECT_EQ( counter.value, 1U );
    }
    std::destroy_at( &counter );
}
#endif // PSI_THRD_LITE_HAS_SHARED_FUTEX

#if PSI_THRD_LITE_HAS_ROBUST_MUTEX
bool add_one( psi::thrd_lite::robust_mutex & mutex, std::uint64_t & value )
{
    using enum psi::thrd_lite::lock_status;
    auto const status{ mutex.lock() };
    if ( ( status != acquired ) && ( status != owner_died ) )
        return false; // nobody can use the lock any more
    if ( status == owner_died )
    {
        value = 0; // repair what the dead process may have left half done
        mutex.make_consistent();
    }
    ++value;
    mutex.unlock();
    return true;
}

TEST( Threading, ARobustMutex )
{
    psi::thrd_lite::robust_mutex mutex;
    std::uint64_t value{ 4 };
    EXPECT_TRUE( add_one( mutex, value ) );
    EXPECT_EQ( value, 5U );
}
#endif // PSI_THRD_LITE_HAS_ROBUST_MUTEX

//==============================================================================
// docs/tuning.md
//==============================================================================

#if PSI_SWEATER_CPU_SHARING
#if defined( __linux__ ) || defined( __APPLE__ )
psi::sweater::cpu_sharing::shared_word * map_shared_word( char const * const name ) noexcept
{
    using word = psi::sweater::cpu_sharing::shared_word;
    int const file{ ::shm_open( name, O_RDWR | O_CREAT, 0600 ) };
    if ( file < 0 )
        return nullptr;
    // A new object gets its size here, filled with zeros. macOS refuses to set the size again.
    struct stat status;
    bool const has_size{ ( ::ftruncate( file, sizeof( word ) ) == 0 ) || ( ( ::fstat( file, &status ) == 0 ) && ( status.st_size > 0 ) ) };
    void * const memory{ has_size ? ::mmap( nullptr, sizeof( word ), PROT_READ | PROT_WRITE, MAP_SHARED, file, 0 ) : MAP_FAILED };
    ::close( file );
    return ( memory != MAP_FAILED ) ? static_cast<word *>( memory ) : nullptr;
}

psi::sweater::cpu_sharing::shared_word * the_shared_word()
{
    // The layout is part of the name: programs that count in another way must not share the word.
    auto const name{ "/my_programs_cpus_" + std::to_string( psi::sweater::cpu_sharing::layout ) };
    return map_shared_word( name.c_str() );
}
#endif // POSIX

TEST( Tuning, SharedCpus )
{
#if defined( __linux__ ) || defined( __APPLE__ )
    auto const name{ "/sweater_docs_" + std::to_string( ::getpid() ) };
    auto const p_word{ map_shared_word( name.c_str() ) };
    ASSERT_NE( p_word, nullptr );
    EXPECT_EQ( map_shared_word( name.c_str() ) != nullptr, true );
    ::shm_unlink( name.c_str() );
    auto & word{ *p_word };
    EXPECT_NE( &the_shared_word, nullptr );
#else
    psi::sweater::cpu_sharing::shared_word word{};
#endif
    psi::sweater::shop pool;
    std::atomic<unsigned> sum{ 0 };

    // The number of CPUs that the processes share: the same in all of them.
    psi::sweater::cpu_sharing const sharing{ word, psi::thrd_lite::get_hardware_concurrency_max() };
    pool.share_cpus( &sharing );
    pool.spread_the_sweat( 1000, [ & ]( std::uint32_t const begin, std::uint32_t const end ) noexcept { sum += end - begin; } );
    pool.share_cpus( nullptr ); // the word and the object may go once the spreads that started before this have ended

    EXPECT_EQ( sum, 1000U );
}
#endif // PSI_SWEATER_CPU_SHARING

#if PSI_SWEATER_MACHINE_LOAD_LIMIT
TEST( Tuning, TheMachineLoad )
{
    psi::sweater::shop pool;

    bool const limited{ pool.limit_by_machine_load() }; // false if /proc/loadavg cannot be read

    EXPECT_TRUE( limited );
}
#endif // PSI_SWEATER_MACHINE_LOAD_LIMIT

#if PSI_SWEATER_HAS_WORKER_INIT_HOOK
std::atomic<unsigned> workers_set_up{ 0 };
void set_up_this_thread() noexcept { ++workers_set_up; }
#endif

//------------------------------------------------------------------------------
} // anonymous namespace
//------------------------------------------------------------------------------

#if PSI_SWEATER_HAS_WORKER_INIT_HOOK
void psi::sweater::generic::events::worker_thread_init( hardware_concurrency_t /*worker_index*/ ) noexcept
{
    set_up_this_thread(); // for example mi_thread_init(), or a name for the profiler
}

TEST( Tuning, TheWorkerThreadHook )
{
    psi::sweater::shop pool;
    std::atomic<bool> set_up_before_work{ false };
    ASSERT_TRUE( pool.fire_and_forget( [ & ]() noexcept { set_up_before_work = ( workers_set_up != 0 ); } ) );
    EXPECT_TRUE( psi::sweater::wait_until_idle() );
    EXPECT_TRUE( set_up_before_work );
}
#endif // PSI_SWEATER_HAS_WORKER_INIT_HOOK
