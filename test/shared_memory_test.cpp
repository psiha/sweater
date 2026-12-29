//==============================================================================
// The process shared primitives (sharing::process_shared, robust_mutex) used
// by separate processes, each of which maps the shared memory segment at its
// own address. The test executable starts copies of itself as the other
// processes (main() below dispatches on --child), kills some of them while
// they hold or wait on a primitive, and checks what the survivors see.
//==============================================================================

#include <psi/sweater/threading/cpp/spin_lock.hpp>
#include <psi/sweater/threading/futex.hpp>
#include <psi/sweater/threading/futex_barrier.hpp>
#include <psi/sweater/threading/futex_rw_mutex.hpp>
#include <psi/sweater/threading/robust_mutex.hpp>
#include <psi/sweater/threading/semaphore.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
extern char ** environ;
#endif
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

#if PSI_THRD_LITE_HAS_SHARED_FUTEX

namespace
{
    using namespace std::chrono_literals;

    constexpr auto shared = sharing::process_shared;

    // Everything the processes of one test share. The parent constructs it in
    // a fresh segment, the children only map it.
    struct shared_state
    {
        std::atomic<std::uint32_t>       ready     { 0 }; // the children count themselves in here
        std::atomic<std::uintptr_t>      child_view{ 0 }; // where a child mapped the segment
        std::atomic<std::uint32_t>       taken     { 0 }; // tokens the workers took from ping
        basic_futex<shared>              word      { 0 };
        basic_futex_rw_mutex<shared>     rw_mutex  ;
        basic_futex_semaphore<shared>    ping      ;
        basic_futex_semaphore<shared>    pong      ;
        basic_futex_barrier<shared>      barrier   ;
        spin_lock                        spinner   ;
#if PSI_THRD_LITE_HAS_ROBUST_MUTEX
        robust_mutex                     robust    ;
#endif
        std::uint64_t                    counter   { 0 }; // protected by whichever lock the test exercises
    }; // struct shared_state

    constexpr std::size_t segment_size{ 64 * 1024 };
    static_assert( sizeof( shared_state ) <= segment_size );

    constexpr auto     child_timeout{ 30s };
    constexpr unsigned increments   { 20'000 };
    constexpr unsigned workers      { 4 };
    constexpr unsigned worker_tokens{ 5'000 };

    char const * self_path{}; // argv[ 0 ], to start the children


    // A named shared memory segment, mapped as often as the caller asks.
    class segment
    {
    public:
        explicit segment( std::string name, bool const create = false ) : name_{ std::move( name ) }, owner_{ create }
        {
#ifdef _WIN32
            handle_ = create
                ? ::CreateFileMappingA( INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, segment_size, name_.c_str() )
                : ::OpenFileMappingA  ( FILE_MAP_ALL_ACCESS, FALSE, name_.c_str() );
            if ( !handle_ ) { std::fprintf( stderr, "cannot open segment %s: %lu\n", name_.c_str(), ::GetLastError() ); std::abort(); }
#else
            fd_ = ::shm_open( name_.c_str(), create ? ( O_CREAT | O_EXCL | O_RDWR ) : O_RDWR, 0600 );
            if ( fd_ < 0 || ( create && ::ftruncate( fd_, segment_size ) != 0 ) ) { std::perror( "shm_open" ); std::abort(); }
#endif
        }
        segment( segment const & ) = delete;
        ~segment()
        {
            for ( auto const view : views_ )
            {
#ifdef _WIN32
                ::UnmapViewOfFile( view );
#else
                ::munmap( view, segment_size );
#endif
            }
#ifdef _WIN32
            ::CloseHandle( handle_ );
#else
            ::close( fd_ );
            if ( owner_ )
                ::shm_unlink( name_.c_str() );
#endif
        }

        void * map()
        {
#ifdef _WIN32
            void * const view{ ::MapViewOfFile( handle_, FILE_MAP_ALL_ACCESS, 0, 0, segment_size ) };
#else
            void *       view{ ::mmap( nullptr, segment_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0 ) };
            if ( view == MAP_FAILED ) view = nullptr;
#endif
            if ( !view ) { std::fprintf( stderr, "cannot map segment %s\n", name_.c_str() ); std::abort(); }
            views_.push_back( view );
            return view;
        }

        std::string const & name() const noexcept { return name_; }

    private:
        std::string          name_;
        [[ maybe_unused ]] bool owner_; // only the POSIX unlink reads it
        std::vector<void *>  views_;
#ifdef _WIN32
        HANDLE               handle_{};
#else
        int                  fd_{ -1 };
#endif
    }; // class segment

    std::string new_segment_name()
    {
        static std::atomic<unsigned> counter{ 0 };
#ifdef _WIN32
        auto const pid{ static_cast<unsigned long>( ::GetCurrentProcessId() ) };
        return "Local\\psw" + std::to_string( pid ) + '_' + std::to_string( counter++ );
#else
        // macOS limits the name to 31 characters
        return "/psw" + std::to_string( ::getpid() ) + '_' + std::to_string( counter++ );
#endif
    }


    // A copy of this executable running one child scenario (child_main below).
    class child_process
    {
    public:
        child_process( char const * const scenario, segment const & shm, void const * const parent_view )
        {
            auto const view{ std::to_string( reinterpret_cast<std::uintptr_t>( parent_view ) ) };
#ifdef _WIN32
            char path[ MAX_PATH ];
            ::GetModuleFileNameA( nullptr, path, MAX_PATH );
            std::string command_line{ std::string{ '"' } + path + "\" --child " + scenario + ' ' + shm.name() + ' ' + view };
            STARTUPINFOA        startup{}; startup.cb = sizeof( startup );
            PROCESS_INFORMATION process;
            if ( !::CreateProcessA( path, command_line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process ) )
                std::abort();
            ::CloseHandle( process.hThread );
            process_ = process.hProcess;
#else
            std::string arguments[]{ self_path, "--child", scenario, shm.name(), view, std::to_string( ::getpid() ) };
            char * argv[]{ arguments[ 0 ].data(), arguments[ 1 ].data(), arguments[ 2 ].data(), arguments[ 3 ].data(), arguments[ 4 ].data(), arguments[ 5 ].data(), nullptr };
            if ( ::posix_spawn( &pid_, self_path, nullptr, nullptr, argv, environ ) != 0 )
                std::abort();
#endif
        }
#ifdef _WIN32
        child_process( child_process && other ) noexcept : process_{ other.process_ }, running_{ std::exchange( other.running_, false ) } {}
#else
        child_process( child_process && other ) noexcept : pid_    { other.pid_     }, running_{ std::exchange( other.running_, false ) } {}
#endif
        ~child_process() { if ( running_ ) kill(); }

        // The exit code, or -1 when the child did not exit in time (it is then killed).
        int join( std::chrono::milliseconds const timeout = child_timeout )
        {
#ifdef _WIN32
            if ( ::WaitForSingleObject( process_, static_cast<DWORD>( timeout.count() ) ) != WAIT_OBJECT_0 )
            {
                kill();
                return -1;
            }
            DWORD code;
            ::GetExitCodeProcess( process_, &code );
            ::CloseHandle( process_ );
            running_ = false;
            return static_cast<int>( code );
#else
            auto const deadline{ std::chrono::steady_clock::now() + timeout };
            for ( ; ; )
            {
                int status;
                if ( ::waitpid( pid_, &status, WNOHANG ) == pid_ )
                {
                    running_ = false;
                    return WIFEXITED( status ) ? WEXITSTATUS( status ) : 128 + WTERMSIG( status );
                }
                if ( std::chrono::steady_clock::now() > deadline )
                {
                    kill();
                    return -1;
                }
                std::this_thread::sleep_for( 5ms );
            }
#endif
        }

        // Kills the child the hard way (SIGKILL, TerminateProcess): it runs no
        // cleanup at all, as if it crashed.
        void kill()
        {
#ifdef _WIN32
            ::TerminateProcess( process_, 9 );
            ::WaitForSingleObject( process_, INFINITE );
            ::CloseHandle( process_ );
#else
            ::kill( pid_, SIGKILL );
            int status;
            ::waitpid( pid_, &status, 0 );
#endif
            running_ = false;
        }

    private:
#ifdef _WIN32
        HANDLE process_{};
#else
        pid_t  pid_{};
#endif
        bool   running_{ true };
    }; // class child_process


    // A fresh segment with a freshly constructed shared_state, mapped by this
    // process.
    struct fixture
    {
        segment        shm  { new_segment_name(), true };
        void   * const view { shm.map() };
        shared_state & state{ *std::construct_at( static_cast<shared_state *>( view ) ) };

        ~fixture() { std::destroy_at( &state ); }

        child_process spawn( char const * const scenario ) { return child_process{ scenario, shm, view }; }

        void wait_until_ready( std::uint32_t const children ) const
        {
            auto const deadline{ std::chrono::steady_clock::now() + child_timeout };
            while ( state.ready.load() < children )
            {
                ASSERT_LT( std::chrono::steady_clock::now(), deadline ) << "the children did not start";
                std::this_thread::sleep_for( 1ms );
            }
        }
    }; // struct fixture

    [[ noreturn ]] void sleep_until_killed() { for ( ; ; ) std::this_thread::sleep_for( 1h ); }

#ifndef _WIN32
    // When the test is killed, nobody kills or wakes its children: they end by
    // themselves.
    void end_with( ::pid_t const parent )
    {
        std::thread{ [ parent ]
        {
            while ( ::getppid() == parent )
                std::this_thread::sleep_for( 100ms );
            std::_Exit( 1 );
        } }.detach();
    }
#endif // !Windows

    // The other processes. Exit code 0 means success.
    int child_main( std::string_view const scenario, char const * const segment_name, char const * const parent_view )
    {
        segment shm{ segment_name };
        // Map the segment somewhere else than the parent did, to prove that
        // nothing depends on the address.
        void * view{ shm.map() };
        if ( reinterpret_cast<std::uintptr_t>( view ) == std::strtoull( parent_view, nullptr, 10 ) )
            view = shm.map();
        auto & state{ *static_cast<shared_state *>( view ) };
        state.child_view = reinterpret_cast<std::uintptr_t>( view );

        if ( scenario == "futex_wait" )
        {
            state.ready.fetch_add( 1 );
            while ( state.word.load() == 0 )
            {
                if ( !state.word.wait_if_equal_for( 0, child_timeout ) )
                    return 2;
            }
            return state.word.load() == 1 ? 0 : 3;
        }
        if ( scenario == "futex_wait_until_killed" )
        {
            state.ready.fetch_add( 1 );
            for ( ; ; ) state.word.wait_if_equal( 0 );
        }
        if ( scenario == "rw_mutex_count" )
        {
            for ( auto i{ 0U }; i < increments; ++i )
            {
                {
                    std::scoped_lock const writer{ state.rw_mutex };
                    auto const counted{ state.counter };
                    state.counter = counted + 1;
                }
                if ( i % 16 == 0 )
                {
                    std::shared_lock const reader{ state.rw_mutex };
                    auto const first{ state.counter };
                    std::this_thread::yield();
                    if ( state.counter != first )
                        return 2;
                }
            }
            return 0;
        }
        if ( scenario == "rw_mutex_hold_until_killed" )
        {
            state.rw_mutex.lock();
            state.ready.fetch_add( 1 );
            sleep_until_killed();
        }
        if ( scenario == "semaphore_echo" )
        {
            state.ready.fetch_add( 1 );
            for ( auto i{ 0U }; i < 1000; ++i )
            {
                state.ping.wait();
                state.pong.signal();
            }
            return 0;
        }
        if ( scenario == "semaphore_worker" )
        {
            state.ready.fetch_add( 1 );
            for ( auto i{ 0U }; i < worker_tokens; ++i )
            {
                state.ping.wait();
                state.taken.fetch_add( 1 );
                state.pong.signal();
            }
            return 0;
        }
        if ( scenario == "semaphore_wait_until_killed" )
        {
            state.ready.fetch_add( 1 );
            state.ping.wait();
            return 2; // nobody signals before the parent kills this process
        }
        if ( scenario == "barrier_arrive" )
        {
            state.ready.fetch_add( 1 );
            state.barrier.arrive();
            return 0;
        }
        if ( scenario == "spin_lock_count" )
        {
            for ( auto i{ 0U }; i < increments; ++i )
            {
                std::scoped_lock const lock{ state.spinner };
                state.counter = state.counter + 1;
            }
            return 0;
        }
#if PSI_THRD_LITE_HAS_ROBUST_MUTEX
        if ( scenario == "robust_hold_until_killed" )
        {
            if ( state.robust.lock() != lock_status::acquired )
                return 2;
            state.counter = 1; // a half done update
            state.ready.fetch_add( 1 );
            sleep_until_killed();
        }
        if ( scenario == "robust_exit_while_holding" )
        {
            if ( state.robust.lock() != lock_status::acquired )
                return 2;
            state.counter = 1;
            std::_Exit( 0 );
        }
#endif
        std::fprintf( stderr, "unknown child scenario %.*s\n", static_cast<int>( scenario.size() ), scenario.data() );
        return 100;
    }
} // anonymous namespace


TEST( SharedMemory, FutexWakesAnotherProcess )
{
    fixture f;
    auto child{ f.spawn( "futex_wait" ) };
    f.wait_until_ready( 1 );
    std::this_thread::sleep_for( 50ms ); // let it park
    f.state.word.store( 1 );
    f.state.word.wake_all();
    EXPECT_EQ( child.join(), 0 );
    EXPECT_NE( f.state.child_view.load(), reinterpret_cast<std::uintptr_t>( f.view ) ) << "the child mapped the segment at the parent's address";
}

TEST( SharedMemory, FutexWakesThroughAnotherMapping )
{
    // One process, two mappings of one segment at two addresses.
    fixture f;
    auto & other_view{ *static_cast<shared_state *>( f.shm.map() ) };
    ASSERT_NE( static_cast<void *>( &other_view ), f.view );

    std::atomic<bool> woken{ false };
    std::thread waiter{ [ & ]
    {
        while ( other_view.word.load() == 0 )
            other_view.word.wait_if_equal( 0 );
        woken = true;
    } };
    std::this_thread::sleep_for( 50ms );
    EXPECT_FALSE( woken.load() );
    f.state.word.store( 1 );
    f.state.word.wake_one();
    waiter.join();
    EXPECT_TRUE( woken.load() );
}

TEST( SharedMemory, FutexTimedWait )
{
    fixture f;
    auto const start  { std::chrono::steady_clock::now() };
    auto const woken  { f.state.word.wait_if_equal_for( 0, 50ms ) };
    auto const elapsed{ std::chrono::steady_clock::now() - start };
    EXPECT_FALSE( woken );
    EXPECT_GE( elapsed, 49ms ); // the timeout never ends early (a millisecond of slack for clock granularity)

    EXPECT_FALSE( f.state.word.wait_if_equal_for( 0, 0ms ) ); // no time to sleep at all
    EXPECT_TRUE ( f.state.word.wait_if_equal_for( 1, 1s  ) ); // the value does not match: returns at once
}

TEST( SharedMemory, FutexWaiterKilled )
{
    // A waiter that dies leaves nothing behind that keeps the next waiter
    // from being woken.
    fixture f;
    {
        auto doomed{ f.spawn( "futex_wait_until_killed" ) };
        f.wait_until_ready( 1 );
        std::this_thread::sleep_for( 50ms );
        doomed.kill();
    }
    auto survivor{ f.spawn( "futex_wait" ) };
    f.wait_until_ready( 2 );
    std::this_thread::sleep_for( 50ms );
    f.state.word.store( 1 );
    f.state.word.wake_one();
    EXPECT_EQ( survivor.join(), 0 );
}

TEST( SharedMemory, RwMutexExcludesAcrossProcesses )
{
    fixture f;
    std::vector<child_process> children;
    for ( auto i{ 0 }; i < 3; ++i )
        children.push_back( f.spawn( "rw_mutex_count" ) );
    for ( auto i{ 0U }; i < increments; ++i )
    {
        std::scoped_lock const writer{ f.state.rw_mutex };
        f.state.counter = f.state.counter + 1;
    }
    for ( auto & child : children )
        EXPECT_EQ( child.join(), 0 );
    EXPECT_EQ( f.state.counter, 4 * increments );
}

TEST( SharedMemory, RwMutexHolderKilledKeepsItLocked )
{
    // The documented limit: nothing records the holder, so its death leaves
    // the lock held (robust_mutex is the lock that detects that).
    fixture f;
    auto holder{ f.spawn( "rw_mutex_hold_until_killed" ) };
    f.wait_until_ready( 1 );
    holder.kill();
    EXPECT_FALSE( f.state.rw_mutex.try_lock() );
    EXPECT_FALSE( f.state.rw_mutex.try_lock_shared() );
}

TEST( SharedMemory, SemaphoreAcrossProcesses )
{
    fixture f;
    auto echo{ f.spawn( "semaphore_echo" ) };
    for ( auto i{ 0U }; i < 1000; ++i )
    {
        f.state.ping.signal();
        f.state.pong.wait();
    }
    EXPECT_EQ( echo.join(), 0 );
}

TEST( SharedMemory, SemaphoreManyProcesses )
{
    // Several processes sleep on one semaphore at once, and the tokens arrive
    // one, two or three at a time, so that every wake finds a different number
    // of sleepers from different processes. A lost wake hangs the test.
    fixture f;
    std::vector<child_process> children;
    for ( auto i{ 0U }; i < workers; ++i )
        children.push_back( f.spawn( "semaphore_worker" ) );
    f.wait_until_ready( workers );
    auto signaled{ 0U };
    for ( auto burst{ 1U }; signaled < workers * worker_tokens; burst = burst % 3 + 1 )
    {
        auto const count{ std::min( burst, workers * worker_tokens - signaled ) };
        f.state.ping.signal( static_cast<hardware_concurrency_t>( count ) );
        for ( auto i{ 0U }; i < count; ++i )
            f.state.pong.wait();
        signaled += count;
    }
    for ( auto & child : children )
        EXPECT_EQ( child.join(), 0 );
    EXPECT_EQ( f.state.taken.load(), workers * worker_tokens );
}

TEST( SharedMemory, SemaphoreWaiterKilled )
{
    // A waiter that dies in debt costs a token but does not block the
    // waiters after it.
    fixture f;
    {
        auto doomed{ f.spawn( "semaphore_wait_until_killed" ) };
        f.wait_until_ready( 1 );
        std::this_thread::sleep_for( 50ms );
        doomed.kill();
    }
    auto echo{ f.spawn( "semaphore_echo" ) };
    for ( auto i{ 0U }; i < 1000; ++i )
    {
        f.state.ping.signal();
        f.state.pong.wait();
    }
    EXPECT_EQ( echo.join(), 0 );
}

TEST( SharedMemory, BarrierAcrossProcesses )
{
    fixture f;
    f.state.barrier.initialize( 3 );
    std::vector<child_process> children;
    for ( auto i{ 0 }; i < 3; ++i )
        children.push_back( f.spawn( "barrier_arrive" ) );
    f.state.barrier.wait();
    EXPECT_TRUE( f.state.barrier.everyone_arrived() );
    for ( auto & child : children )
        EXPECT_EQ( child.join(), 0 );
}

TEST( SharedMemory, BarrierCountsMoreArrivalsThanAWorkerIndexHolds )
{
    // The participants of a shared barrier can outnumber the largest worker
    // index (255 or 65535, depending on the platform). A count cut to 8 or
    // 16 bits turns 65536 pending arrivals into none.
    fixture f;
    constexpr std::uint32_t arrivals{ 65'536 };
    for ( auto i{ 0U }; i < arrivals; ++i )
        f.state.barrier.add_expected_arrival();
    EXPECT_EQ   ( f.state.barrier.actives(), arrivals );
    EXPECT_FALSE( f.state.barrier.everyone_arrived() );
    for ( auto i{ 0U }; i < arrivals; ++i )
        f.state.barrier.arrive();
    EXPECT_TRUE( f.state.barrier.everyone_arrived() );
}

TEST( SharedMemory, SpinLockAcrossProcesses )
{
    // spin_lock needs no policy: an atomic_flag is lock free and so address
    // free.
    fixture f;
    std::vector<child_process> children;
    for ( auto i{ 0 }; i < 3; ++i )
        children.push_back( f.spawn( "spin_lock_count" ) );
    for ( auto i{ 0U }; i < increments; ++i )
    {
        std::scoped_lock const lock{ f.state.spinner };
        f.state.counter = f.state.counter + 1;
    }
    for ( auto & child : children )
        EXPECT_EQ( child.join(), 0 );
    EXPECT_EQ( f.state.counter, 4 * increments );
}

#if PSI_THRD_LITE_HAS_ROBUST_MUTEX
TEST( SharedMemory, RobustMutexOwnerKilled )
{
    fixture f;
    auto owner{ f.spawn( "robust_hold_until_killed" ) };
    f.wait_until_ready( 1 );
    owner.kill();
    ASSERT_EQ( f.state.robust.lock(), lock_status::owner_died );
    EXPECT_EQ( f.state.counter, 1U );
    f.state.counter = 0; // repaired
    f.state.robust.make_consistent();
    f.state.robust.unlock();
    ASSERT_EQ( f.state.robust.lock(), lock_status::acquired );
    f.state.robust.unlock();
}

TEST( SharedMemory, RobustMutexOwnerKilledWhileWaiterBlocks )
{
    // Here a waiter is already blocked when the owner dies.
    fixture f;
    auto owner{ f.spawn( "robust_hold_until_killed" ) };
    f.wait_until_ready( 1 );
    std::atomic<lock_status> status{ lock_status::busy };
    std::atomic<bool>        locked{ false };
    std::thread waiter{ [ & ]
    {
        auto const result{ f.state.robust.lock() };
        locked = true;
        if ( result == lock_status::owner_died )
            f.state.robust.make_consistent();
        if ( result == lock_status::acquired || result == lock_status::owner_died )
            f.state.robust.unlock();
        status = result;
    } };
    std::this_thread::sleep_for( 50ms );
    EXPECT_FALSE( locked.load() );
    owner.kill();
    waiter.join();
    EXPECT_EQ( status.load(), lock_status::owner_died );
}

TEST( SharedMemory, RobustMutexNotRecoverable )
{
    fixture f;
    auto owner{ f.spawn( "robust_exit_while_holding" ) };
    EXPECT_EQ( owner.join(), 0 );
    ASSERT_EQ( f.state.robust.lock(), lock_status::owner_died );
    f.state.robust.unlock(); // without make_consistent
    EXPECT_EQ( f.state.robust.lock    (), lock_status::not_recoverable );
    EXPECT_EQ( f.state.robust.try_lock(), lock_status::not_recoverable );
}

// Not recursive: the owner that tries again is told that the lock is taken, as any
// other thread, and one unlock() is enough.
TEST( SharedMemory, RobustMutexIsNotRecursive )
{
    fixture f;
    auto & robust{ f.state.robust };
    ASSERT_EQ( robust.lock    (       ), lock_status::acquired );
    EXPECT_EQ( robust.try_lock(       ), lock_status::busy     );
    robust.unlock();
    std::thread{ [ &robust ]
    {
        EXPECT_EQ( robust.try_lock(), lock_status::acquired );
        robust.unlock();
    } }.join();
}

TEST( SharedMemory, RobustMutexTimedLock )
{
    fixture f;
    ASSERT_EQ( f.state.robust.lock(), lock_status::acquired );
    std::thread contender{ [ & ]
    {
        auto const start{ std::chrono::steady_clock::now() };
        EXPECT_EQ( f.state.robust.try_lock_for( 50ms ), lock_status::busy );
        EXPECT_GE( std::chrono::steady_clock::now() - start, 49ms );
        EXPECT_EQ( f.state.robust.try_lock(), lock_status::busy );
    } };
    contender.join();
    f.state.robust.unlock();
    std::thread{ [ & ]
    {
        EXPECT_EQ( f.state.robust.try_lock_for( 50ms ), lock_status::acquired );
        f.state.robust.unlock();
    } }.join();
}

// "For ever": now + the timeout does not fit the clock.
TEST( SharedMemory, RobustMutexTakesTheLongestTimeout )
{
    fixture f;
    auto & robust{ f.state.robust };
    ASSERT_EQ( robust.lock(), lock_status::acquired );
    std::thread contender{ [ &robust ]
    {
        auto const status{ robust.try_lock_for( std::chrono::nanoseconds::max() ) };
        EXPECT_EQ( status, lock_status::acquired );
        if ( status == lock_status::acquired )
            robust.unlock();
    } };
    std::this_thread::sleep_for( 50ms );
    robust.unlock();
    contender.join();
}
#endif // PSI_THRD_LITE_HAS_ROBUST_MUTEX

#endif // PSI_THRD_LITE_HAS_SHARED_FUTEX

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------

int main( int argc, char * argv[] )
{
#if PSI_THRD_LITE_HAS_SHARED_FUTEX
    psi::thrd_lite::self_path = argv[ 0 ];
    if ( argc >= 5 && std::string_view{ argv[ 1 ] } == "--child" )
    {
#ifndef _WIN32
        psi::thrd_lite::end_with( static_cast<::pid_t>( std::strtol( argv[ 5 ], nullptr, 10 ) ) );
#endif // !Windows
        return psi::thrd_lite::child_main( argv[ 2 ], argv[ 3 ], argv[ 4 ] );
    }
#endif
    ::testing::InitGoogleTest( &argc, argv );
    return RUN_ALL_TESTS();
}
