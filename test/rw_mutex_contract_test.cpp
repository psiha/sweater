//==============================================================================
// The behavioral contracts shared by the rw-mutex family, as typed test suites
// run once per mutex type.
//
// Suite map:
//   - MutexContract           : rw_mutex, futex_rw_mutex,
//                               reader_preferring_rw_mutex,
//                               reader_preferring_futex_rw_mutex
//       Preference-independent mutual-exclusion invariants.
//   - WriterPreferringContract: rw_mutex, futex_rw_mutex
//       A new reader is blocked once a writer is queued.
//   - ReaderPreferringContract: reader_preferring_rw_mutex,
//                               reader_preferring_futex_rw_mutex
//       Same-thread nested reads never deadlock behind a queued writer
//       (unconditional on every platform -- both mechanisms guarantee this,
//       see rrw_mutex.hpp and futex_rw_mutex.hpp). New-reader-admission is
//       trait-gated (mutex_test_traits.hpp): unconditional for the futex
//       type, glibc-only for reader_preferring_rw_mutex (see rrw_mutex.hpp:
//       everywhere else that name is basic_rrw_mutex, which is "still
//       writer-preferring underneath").
//   - OverlappingReaders      : all of the above and basic_rrw_mutex
//       Readers that never leave the lock free: a waiting writer gets in where
//       it keeps new readers out, and only there. SRWLOCK promises neither
//       (mutex_test_traits.hpp).
//   - GuardContract           : rw_mutex, reader_preferring_rw_mutex
//       RAII guards / std::shared_lock interop -- these two are the only
//       types rw_lock/basic_ro_lock bind to (futex_rw_mutex and
//       reader_preferring_futex_rw_mutex are a separate, non-rw_mutex-
//       derived hierarchy, see futex_rw_mutex.hpp).
//   - FutexOnlyContract       : futex_rw_mutex, reader_preferring_futex_rw_mutex
//       Properties the two futex_rw_mutex.hpp types already shared with each
//       other (copyability, stress) but not with the rw_mutex family --
//       deliberately NOT folded into MutexContract: neither
//       reader_preferring_rw_mutex nor plain rw_mutex had stress coverage
//       before this consolidation, and a true reader-preferring lock (the
//       glibc reader_preferring_rw_mutex) can legitimately starve a writer
//       under this stress shape's sustained read load, which would hang the
//       test rather than fail it cleanly. Adding that coverage is a separate,
//       deliberate decision, not a byproduct of de-duplication.
//==============================================================================

#include "mutex_test_traits.hpp"

#include <psi/sweater/threading/futex_rw_mutex.hpp>
#include <psi/sweater/threading/mutex.hpp>
#include <psi/sweater/threading/rrw_mutex.hpp>
#include <psi/sweater/threading/rw_mutex.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

namespace
{
#ifdef PTHREAD_RWLOCK_WRITER_NONRECURSIVE_INITIALIZER_NP
    // Where the preferences come from the glibc rwlock kinds, the writer
    // preferring mutex is rw_mutex itself and the reader preferring one a
    // distinct type derived from it. Both bind to rw_lock's rw_mutex &.
    static_assert(  std::is_same_v<writer_preferring_rw_mutex, rw_mutex> );
    static_assert( !std::is_same_v<reader_preferring_rw_mutex, rw_mutex> );
    static_assert(  std::is_base_of_v<rw_mutex, reader_preferring_rw_mutex> );
    static_assert(  std::is_same_v<rrw_mutex, reader_preferring_rw_mutex> );
#endif

    struct TypeNames
    {
        template <class T>
        static std::string GetName( int )
        {
            if constexpr ( std::is_same_v<T, rw_mutex> ) { return "rw_mutex"; }
            else
            if constexpr ( std::is_same_v<T, futex_rw_mutex> ) { return "futex_rw_mutex"; }
            else
            if constexpr ( std::is_same_v<T, reader_preferring_rw_mutex> ) { return "reader_preferring_rw_mutex"; }
            else
            if constexpr ( std::is_same_v<T, reader_preferring_futex_rw_mutex> ) { return "reader_preferring_futex_rw_mutex"; }
            else
            if constexpr ( std::is_same_v<T, basic_rrw_mutex<std::vector<detail::read_hold>>> ) { return "basic_rrw_mutex"; }
            else
            { return "unknown_mutex_type"; }
        }
    };
} // anonymous namespace

//==============================================================================
// MutexContract
//==============================================================================

template <class Mutex>
struct MutexContract : ::testing::Test {};

using MutexContractTypes = ::testing::Types
<
    rw_mutex,
    futex_rw_mutex,
    reader_preferring_rw_mutex,
    reader_preferring_futex_rw_mutex
>;
TYPED_TEST_SUITE( MutexContract, MutexContractTypes, TypeNames );

TYPED_TEST( MutexContract, UncontendedTryLock )
{
    TypeParam m;
    EXPECT_FALSE( m.is_locked() );

    EXPECT_TRUE( m.try_acquire_rw() );
    EXPECT_TRUE( m.is_locked() );
    EXPECT_FALSE( m.try_acquire_ro() ); // exclusive: no reader admitted while held
    EXPECT_FALSE( m.try_acquire_rw() ); // and no second writer either
    m.release_rw();
    EXPECT_FALSE( m.is_locked() );

    EXPECT_TRUE( m.try_acquire_ro() );
    EXPECT_TRUE( m.is_locked() );
    EXPECT_FALSE( m.try_acquire_rw() ); // writer excluded while any reader holds
    m.release_ro();
    EXPECT_FALSE( m.is_locked() );
}

TYPED_TEST( MutexContract, SharedReadersConcurrentExcludeWriter )
{
    TypeParam m;
    m.acquire_ro();

    std::atomic<bool> other_read_ok { false };
    std::atomic<bool> write_excluded{ false };
    std::thread other{ [&]
    {
        if ( m.try_acquire_ro() ) // a second thread can read concurrently
        {
            other_read_ok = true;
            write_excluded = !m.try_acquire_rw(); // ...but nobody can write
            m.release_ro();
        }
    } };
    other.join();
    EXPECT_TRUE( other_read_ok .load() );
    EXPECT_TRUE( write_excluded.load() );

    m.release_ro();
    EXPECT_TRUE( m.try_acquire_rw() );
    m.release_rw();
}

TYPED_TEST( MutexContract, WriterExcludesEverything )
{
    TypeParam m;
    m.acquire_rw();

    std::atomic<int> failures{ 0 };
    std::thread other{ [&]
    {
        if ( !m.try_acquire_ro() ) { ++failures; } else { m.release_ro(); }
        if ( !m.try_acquire_rw() ) { ++failures; } else { m.release_rw(); }
    } };
    other.join();
    EXPECT_EQ( failures.load(), 2 );

    m.release_rw();
    EXPECT_TRUE( m.try_acquire_rw() );
    m.release_rw();
}

TYPED_TEST( MutexContract, WriterBlocksUntilReaderReleases )
{
    TypeParam m;
    std::atomic<bool> writer_acquired{ false };

    m.acquire_ro();
    std::thread writer{ [&]
    {
        m.acquire_rw();
        writer_acquired = true;
        m.release_rw();
    } };

    std::this_thread::sleep_for( std::chrono::milliseconds{ 50 } );
    EXPECT_FALSE( writer_acquired.load() ); // still parked behind the read hold
    m.release_ro();
    writer.join();
    EXPECT_TRUE( writer_acquired.load() );
}

//==============================================================================
// WriterPreferringContract
//==============================================================================

template <class Mutex>
struct WriterPreferringContract : ::testing::Test {};

using WriterPreferringTypes = ::testing::Types<rw_mutex, futex_rw_mutex>;
TYPED_TEST_SUITE( WriterPreferringContract, WriterPreferringTypes, TypeNames );

// The defining property: once a writer is queued, a *new* reader (a different
// thread than the one already holding the read side) must not be admitted until
// the writer has run.
TYPED_TEST( WriterPreferringContract, NewReaderBlockedOnceWriterQueued )
{
    TypeParam m;
    std::atomic<bool> reader1_held { false };
    std::atomic<bool> writer_queued{ false };
    std::atomic<bool> reader2_tried{ false };
    std::atomic<bool> reader2_admitted_before_writer{ false };
    std::atomic<bool> writer_done  { false };

    std::thread reader1{ [&]
    {
        m.acquire_ro();
        reader1_held = true;
        while ( !reader2_tried.load() )
        {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for( std::chrono::milliseconds{ 100 } );
        m.release_ro();
    } };

    while ( !reader1_held.load() )
    {
        std::this_thread::yield();
    }

    std::thread writer{ [&]
    {
        writer_queued = true;
        m.acquire_rw();
        writer_done = true;
        m.release_rw();
    } };

    while ( !writer_queued.load() )
    {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for( std::chrono::milliseconds{ 20 } ); // let the writer actually park

    std::thread reader2{ [&]
    {
        if ( m.try_acquire_ro() )
        {
            reader2_admitted_before_writer = true;
            m.release_ro();
        }
        reader2_tried = true;
    } };

    reader1.join();
    reader2.join();
    writer.join();

    EXPECT_FALSE( reader2_admitted_before_writer.load() )
        << "a new reader was admitted while a writer was queued -- not writer-preferring";
    EXPECT_TRUE( writer_done.load() );
    EXPECT_FALSE( m.is_locked() );
}

//==============================================================================
// ReaderPreferringContract
//==============================================================================

template <class Mutex>
struct ReaderPreferringContract : ::testing::Test {};

using ReaderPreferringTypes = ::testing::Types<reader_preferring_rw_mutex, reader_preferring_futex_rw_mutex>;
TYPED_TEST_SUITE( ReaderPreferringContract, ReaderPreferringTypes, TypeNames );

// Uncontended sanity: a nested same-thread read succeeds without hanging/asserting,
// and the write side is unavailable until every read hold (nested + outer) is
// released.
TYPED_TEST( ReaderPreferringContract, NestedReadUncontended )
{
    TypeParam m;
    m.acquire_ro();
    EXPECT_TRUE( m.try_acquire_ro() ); // reentrant: same thread, already held
    m.release_ro();
    EXPECT_FALSE( m.try_acquire_rw() ); // outer hold still live
    m.release_ro();
    EXPECT_TRUE( m.try_acquire_rw() );
    m.release_rw();
}

// The defining property under contention: a nested read acquire on a thread
// already holding the read lock must not block behind a writer that is queued
// for the exclusive lock. Unconditional on every platform for both types here --
// see this file's header comment.
TYPED_TEST( ReaderPreferringContract, NestedReadDoesNotDeadlockBehindQueuedWriter )
{
    TypeParam m;
    std::atomic<bool> reader_held  { false };
    std::atomic<bool> writer_queued{ false };
    std::atomic<bool> nested_done  { false };
    std::atomic<bool> writer_done  { false };

    std::thread writer{ [&]
    {
        while ( !reader_held.load() )
        {
            std::this_thread::yield();
        }
        writer_queued = true;
        m.acquire_rw(); // must block until the OUTER hold below releases
        writer_done = true;
        m.release_rw();
    } };

    m.acquire_ro();
    reader_held = true;
    while ( !writer_queued.load() )
    {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for( std::chrono::milliseconds{ 50 } ); // let the writer actually park

    m.acquire_ro(); // would deadlock here without reader-preference/reentrancy
    nested_done = true;
    m.release_ro();

    EXPECT_TRUE( nested_done.load() ) << "nested read acquire deadlocked behind a queued writer";
    EXPECT_FALSE( writer_done.load() ) << "writer should still be parked behind the outer hold";

    m.release_ro(); // release the outer hold -- only now can the writer succeed
    writer.join();
    EXPECT_TRUE( writer_done.load() );
    EXPECT_FALSE( m.is_locked() );
}

// A copy or a move gives a new, unlocked mutex of the same type, so it has to have
// the same preference: a nested read next to a queued writer must still be admitted.
TYPED_TEST( ReaderPreferringContract, CopiedAndMovedMutexesAdmitNestedReads )
{
    auto const admits_nested_read
    {
        []( TypeParam & m )
        {
            std::atomic<bool> writer_queued{ false };
            m.acquire_ro();
            std::thread writer{ [ & ]
            {
                writer_queued = true;
                m.acquire_rw();
                m.release_rw();
            } };
            while ( !writer_queued.load() )
            {
                std::this_thread::yield();
            }
            std::this_thread::sleep_for( std::chrono::milliseconds{ 50 } ); // let the writer actually park
            auto const admitted{ m.try_acquire_ro() }; // (a plain acquire would hang the test)
            if ( admitted )
            {
                m.release_ro();
            }
            m.release_ro();
            writer.join();
            return admitted;
        }
    };

    TypeParam original;
    TypeParam copied{ original };
    TypeParam moved { std::move( original ) };
    TypeParam assigned;
    assigned = std::move( copied );
    std::vector<TypeParam> grown( 1 );
    grown.reserve( grown.capacity() + 1 );

    EXPECT_TRUE( admits_nested_read( original   ) );
    EXPECT_TRUE( admits_nested_read( copied     ) );
    EXPECT_TRUE( admits_nested_read( moved      ) );
    EXPECT_TRUE( admits_nested_read( assigned   ) );
    EXPECT_TRUE( admits_nested_read( grown[ 0 ] ) );
}

// The inverted property from WriterPreferringContract: a NEW reader (a different
// thread than the one already holding the read side) MUST be admitted even once a
// writer is queued -- that is what "reader preferring" means. Trait-gated: only
// reader_preferring_futex_rw_mutex guarantees this on every platform;
// reader_preferring_rw_mutex only guarantees it where glibc's NP rwlock-kind
// extensions back it with a genuinely reader-preferring OS primitive (see
// mutex_test_traits.hpp / rrw_mutex.hpp).
TYPED_TEST( ReaderPreferringContract, NewReaderAdmittedDespiteQueuedWriter )
{
    if constexpr ( !test::mutex_traits<TypeParam>::admits_reader_with_writer_queued )
    {
        GTEST_SKIP() << "this platform's reader_preferring_rw_mutex is still writer-preferring "
                         "underneath (basic_rrw_mutex, rrw_mutex.hpp) -- new-reader-admission "
                         "under a queued writer does not apply here";
    }
    else
    {
        TypeParam m;
        std::atomic<bool> reader1_held    { false };
        std::atomic<bool> writer_queued   { false };
        std::atomic<bool> reader2_admitted{ false };
        std::atomic<bool> release_reader1 { false };
        std::atomic<bool> writer_done     { false };

        std::thread reader1{ [&]
        {
            m.acquire_ro();
            reader1_held = true;
            while ( !release_reader1.load() )
            {
                std::this_thread::yield();
            }
            m.release_ro();
        } };

        while ( !reader1_held.load() )
        {
            std::this_thread::yield();
        }

        std::thread writer{ [&]
        {
            writer_queued = true;
            m.acquire_rw(); // blocks until reader1 releases
            writer_done = true;
            m.release_rw();
        } };

        while ( !writer_queued.load() )
        {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for( std::chrono::milliseconds{ 20 } ); // let the writer actually park

        std::thread reader2{ [&]
        {
            if ( m.try_acquire_ro() )
            {
                reader2_admitted = true;
                m.release_ro();
            }
        } };
        reader2.join();

        EXPECT_TRUE( reader2_admitted.load() )
            << "a new reader was NOT admitted while a writer was queued -- not reader-preferring";
        EXPECT_FALSE( writer_done.load() ) << "writer should still be parked behind reader1";

        release_reader1 = true;
        reader1.join();
        writer.join();
        EXPECT_TRUE( writer_done.load() );
        EXPECT_FALSE( m.is_locked() );
    }
}

//==============================================================================
// OverlappingReaders
//==============================================================================

// Every reader keeps its lock until another one has got it too, so the lock is
// never free of readers. A writer can then only get in if new readers wait for it:
// the reader before them gives up after `longest_read` without a successor.
// Where writer starvation is unspecified, the writer may get in or not while the
// readers overlap. With every lock it has to get in once they stop.
template <class Mutex>
struct OverlappingReaders : ::testing::Test
{
    static constexpr bool writers_wait_for_all_readers  = test::mutex_traits<Mutex>::admits_reader_with_writer_queued;
    static constexpr bool writer_starvation_unspecified = test::mutex_traits<Mutex>::writer_starvation_unspecified;

    static constexpr int  reader_threads = 3;
    static constexpr auto longest_read   = std::chrono::milliseconds{ 10 };

    OverlappingReaders()
    {
        for ( auto & reader : readers ) { reader = std::thread{ [ this ] { read(); } }; }
        wait_for_reads( 100 );
    }
    ~OverlappingReaders() override
    {
        stop = true;
        for ( auto & reader : readers ) { reader.join(); }
    }

    void read()
    {
        while ( !stop )
        {
            m.acquire_ro();
            auto const last_read{ ++reads };
            auto const start    { std::chrono::steady_clock::now() };
            while ( reads == last_read && !stop )
            {
                if ( !writers_wait_for_all_readers && ( std::chrono::steady_clock::now() - start ) > longest_read )
                {
                    break;
                }
                std::this_thread::yield();
            }
            m.release_ro();
        }
    }

    void wait_for_reads( unsigned const more ) const
    {
        auto const enough{ reads + more };
        while ( reads < enough && !stop ) { std::this_thread::yield(); }
    }

    Mutex                 m;
    std::atomic<bool    > stop { false };
    std::atomic<unsigned> reads{ 0     };
    std::thread           readers[ reader_threads ];
}; // struct OverlappingReaders

using OverlappingReadersTypes = ::testing::Types
<
    rw_mutex,
    futex_rw_mutex,
    reader_preferring_rw_mutex,
    reader_preferring_futex_rw_mutex
#ifdef PTHREAD_RWLOCK_WRITER_NONRECURSIVE_INITIALIZER_NP // elsewhere it is reader_preferring_rw_mutex
    , basic_rrw_mutex<std::vector<detail::read_hold>>
#endif
>;
TYPED_TEST_SUITE( OverlappingReaders, OverlappingReadersTypes, TypeNames );

TYPED_TEST( OverlappingReaders, WriterGetsInOnlyWhereNewReadersWaitForIt )
{
    static constexpr int writes_wanted{ TestFixture::writers_wait_for_all_readers ? 1 : 20 };

    std::atomic<int > writes     { 0     };
    std::atomic<bool> writer_done{ false };
    std::thread writer{ [ & ]
    {
        while ( writes != writes_wanted && !this->stop )
        {
            this->m.acquire_rw();
            auto const in_time{ !this->stop };
            this->m.release_rw();
            if ( in_time )
            {
                ++writes;
                this->wait_for_reads( 10 ); // the readers are back
            }
        }
        while ( !this->stop ) { std::this_thread::yield(); }
        this->m.acquire_rw(); // the readers leave
        this->m.release_rw();
        writer_done = true;
    } };

    auto const happens_within
    {
        []( std::chrono::seconds const time_limit, auto const condition )
        {
            auto const deadline{ std::chrono::steady_clock::now() + time_limit };
            while ( !condition() && std::chrono::steady_clock::now() < deadline )
            {
                std::this_thread::sleep_for( std::chrono::milliseconds{ 1 } );
            }
            return condition();
        }
    };
    using std::chrono::seconds;
    static constexpr bool must_get_in{ !TestFixture::writers_wait_for_all_readers && !TestFixture::writer_starvation_unspecified };
    // Only a writer that has to get in is worth a long wait.
    auto const got_in      { happens_within( seconds{ must_get_in ? 60 : 1 }, [ & ] { return writes == writes_wanted; } ) };
    auto const reads_so_far{ this->reads.load() };
    auto const still_read  { happens_within( seconds{ 60 }, [ & ] { return this->reads != reads_so_far; } ) };
    this->stop = true;
    auto const got_in_alone{ happens_within( seconds{ 10 }, [ & ] { return writer_done.load(); } ) };
    writer.join();

    if constexpr ( !TestFixture::writer_starvation_unspecified )
    {
        EXPECT_EQ( got_in, must_get_in ) << writes << " writes";
    }
    EXPECT_TRUE( still_read   ) << "the readers do not get in either";
    EXPECT_TRUE( got_in_alone ) << "the writer does not get in after the readers stopped";
}

//==============================================================================
// GuardContract -- RAII guards / std::shared_lock interop. Only the two
// rw_mutex-derived types (rw_lock/basic_ro_lock bind to rw_mutex&/Mutex&); the
// futex_rw_mutex family is a separate hierarchy with no guard types of its own
// (see futex_rw_mutex_test.cpp's history -- it always used raw acquire/release).
//==============================================================================

template <class Mutex>
struct GuardContract : ::testing::Test {};

using GuardTypes = ::testing::Types<rw_mutex, reader_preferring_rw_mutex>;
TYPED_TEST_SUITE( GuardContract, GuardTypes, TypeNames );

TYPED_TEST( GuardContract, StdLockInterop )
{
    TypeParam m;
    {
        std::shared_lock const reader{ m };
        EXPECT_FALSE( m.try_lock() );
    }
    {
        std::unique_lock const writer{ m };
        // probe from another thread: a same-thread read attempt while holding the
        // exclusive side is the documented deadlock rw_mutex ASSERTS on in debug builds
        std::atomic<bool> read_excluded{ false };
        std::thread other{ [&]
        {
            if ( m.try_lock_shared() )
            {
                m.unlock_shared();
            }
            else
            {
                read_excluded = true;
            }
        } };
        other.join();
        EXPECT_TRUE( read_excluded.load() );
    }
    {
        std::unique_lock writer{ m, std::try_to_lock };
        EXPECT_TRUE( writer.owns_lock() );
    }
}

// The same rw_lock guard takes either preference (there is no guard type per
// preference).
TYPED_TEST( GuardContract, RwLockTakesEveryPreference )
{
    TypeParam m;
    rw_lock const guard{ m };
    EXPECT_TRUE( m.is_locked() );
}

TYPED_TEST( GuardContract, MovedFromGuardDoesNotRelease )
{
    TypeParam m;
    {
        basic_ro_lock<TypeParam> outer{ m };
        basic_ro_lock<TypeParam> const stolen{ std::move( outer ) }; // outer must not release on destruction
        EXPECT_FALSE( m.try_acquire_rw() );                          // still read-held via `stolen`
    }
    EXPECT_TRUE( m.try_acquire_rw() );
    m.release_rw();
}

// A guard that is assigned releases the lock that it held, and an assignment to
// itself changes nothing.
TYPED_TEST( GuardContract, AssignedGuards )
{
    TypeParam first;
    TypeParam second;
    {
        basic_ro_lock<TypeParam> guard{ first };
        auto & same{ guard };
        guard = std::move( same );
        EXPECT_FALSE( first.try_acquire_rw() ); // still held
        guard = basic_ro_lock<TypeParam>{ second };
        EXPECT_FALSE( first .is_locked     () );
        EXPECT_FALSE( second.try_acquire_rw() );
    }
    EXPECT_FALSE( second.is_locked() );
    {
        rw_lock guard{ first };
        auto & same{ guard };
        guard = std::move( same );
        EXPECT_TRUE( first.is_locked() );
        guard = rw_lock{ second };
        EXPECT_FALSE( first .is_locked() );
        EXPECT_TRUE ( second.is_locked() );
    }
    EXPECT_FALSE( second.is_locked() );
}

#ifndef NDEBUG
// The debug checks of mistakes that hang or corrupt otherwise.
TEST( MutexDeathTest, ALockedMutexCannotBeCopied )
{
    auto const locked_copy{ []
    {
        mutex original;
        original.lock();
        mutex const copy{ original };
    } };
    EXPECT_DEATH( locked_copy(), "dormant" );
}

#ifdef _WIN32 // the others do not know who holds the write side
TEST( MutexDeathTest, AWriterThatTriedCannotLockAgain )
{
    auto const locks_twice{ []
    {
        std::thread{ [] { std::this_thread::sleep_for( std::chrono::seconds{ 20 } ); std::_Exit( 0 ); } }.detach(); // the failure is a hang
        rw_mutex m;
        if ( m.try_acquire_rw() )
            m.acquire_ro();
    } };
    EXPECT_DEATH( locks_twice(), "active_writer_" );
}
#endif // _WIN32
#endif // !NDEBUG

//==============================================================================
// The per-thread record of read holds (read_recursion_registry.hpp), which
// basic_rrw_mutex uses on every platform.
//==============================================================================

namespace
{
    // Records whether it is used after its destructor ran.
    struct checked_holds : std::vector<detail::read_hold>
    {
        using base = std::vector<detail::read_hold>;

        checked_holds() noexcept { ++alive; }
       ~checked_holds() noexcept { --alive; destroyed = true; }

        template <typename ... Args>
        decltype( auto ) emplace_back( Args && ... args )
        {
            if ( destroyed )
                used_after_destruction = true;
            return base::emplace_back( std::forward<Args>( args ) ... );
        }

        bool volatile destroyed{ false };

        static inline std::atomic<int > alive                 { 0     };
        static inline std::atomic<bool> used_after_destruction{ false };
    }; // struct checked_holds

    using checked_rrw_mutex = basic_rrw_mutex<checked_holds>;
} // anonymous namespace

// A lock taken by the destructor of a thread_local or static object can come after
// the thread's record of its read holds was destroyed, so there must be nothing to
// destroy.
TEST( ReadHolds, ALockTakenWhileTheThreadEndsIsTracked )
{
    static checked_rrw_mutex m;
    static std::atomic<bool> nested_read_worked{ false };
    struct locks_at_thread_exit
    {
        ~locks_at_thread_exit() noexcept
        {
            basic_ro_lock<checked_rrw_mutex> const outer{ m };
            nested_read_worked = m.try_acquire_ro();
            if ( nested_read_worked )
                m.release_ro();
        }
        void touch() const noexcept {}
    };
    std::thread{ []
    {
        thread_local locks_at_thread_exit const last_user;
        last_user.touch(); // constructed before the record of read holds, so destroyed after it
        basic_ro_lock<checked_rrw_mutex> const lock{ m };
    } }.join();

    EXPECT_TRUE ( nested_read_worked                       );
    EXPECT_FALSE( checked_holds::used_after_destruction    );
    EXPECT_FALSE( m.is_locked()                            );
    static_assert( std::is_trivially_destructible_v<detail::read_recursion_registry<checked_holds>> );
}

// More locks at once than the record has room for in itself: all are tracked, and
// the memory for the others is freed with the last of them.
TEST( ReadHolds, ManyLocksAtOnce )
{
    static constexpr std::size_t count{ 100 };
    auto const alive_before{ checked_holds::alive.load() };
    std::thread{ [ & ]
    {
        std::vector<checked_rrw_mutex> mutexes( count );
        for ( auto & m : mutexes ) { m.acquire_ro(); }
        for ( auto & m : mutexes ) { EXPECT_TRUE( m.try_acquire_ro() ); } // nested
        for ( auto & m : mutexes ) { m.release_ro(); }
        for ( auto & m : mutexes ) { EXPECT_TRUE( m.is_locked() ); }
        for ( auto & m : mutexes ) { m.release_ro(); }
        for ( auto & m : mutexes ) { EXPECT_FALSE( m.is_locked() ); }

        for ( auto & m : mutexes ) { EXPECT_TRUE( m.try_acquire_ro() ); }
        for ( std::size_t i{ count }; i-- > 0; ) { mutexes[ i ].release_ro(); }
        for ( auto & m : mutexes ) { EXPECT_FALSE( m.is_locked() ); }
        EXPECT_EQ( checked_holds::alive, alive_before );
    } }.join();
}

//==============================================================================
// FutexOnlyContract -- properties the two futex_rw_mutex.hpp types already
// shared with each other, kept scoped to just those two (see this file's
// header comment for why this is not folded into MutexContract).
//==============================================================================

template <class Mutex>
struct FutexOnlyContract : ::testing::Test {};

using FutexOnlyTypes = ::testing::Types<futex_rw_mutex, reader_preferring_futex_rw_mutex>;
TYPED_TEST_SUITE( FutexOnlyContract, FutexOnlyTypes, TypeNames );

// Regression: futex's std::atomic base has a deleted copy ctor, which without
// these types' own explicit copy/move ctors (mirroring rw_mutex's) would silently
// delete the copy/move ctors of ANY type embedding one as a member
// -- not a compile error at this point, just a quietly
// non-copyable/non-movable enclosing type discovered far away at its own use site.
TYPED_TEST( FutexOnlyContract, IsCopyableAndMovable )
{
    static_assert( std::is_copy_constructible_v<TypeParam> );
    static_assert( std::is_move_constructible_v<TypeParam> );

    struct Owner { TypeParam mutex; };
    static_assert( std::is_copy_constructible_v<Owner> );
    static_assert( std::is_move_constructible_v<Owner> );

    Owner original;
    Owner copied{ original }; // must not deadlock/assert: source is dormant
    Owner moved{ std::move( original ) };
    EXPECT_FALSE( copied.mutex.is_locked() );
    EXPECT_FALSE( moved.mutex.is_locked() );
}

// Stress/invariant test: many reader and writer threads hammer a shared counter
// guarded by the mutex; an exclusive holder must observe itself as the sole
// holder (no concurrent reader or second writer), and readers must never observe
// a writer concurrently. Also exercises that every writer eventually gets in (no
// permanent starvation / no deadlock) under sustained contention -- deliberately
// NOT run against reader_preferring_rw_mutex, see this file's header comment.
TYPED_TEST( FutexOnlyContract, StressMutualExclusionAndProgress )
{
    TypeParam m;
    std::atomic<int>  active_readers{ 0 };
    std::atomic<bool> writer_active { false };
    std::atomic<bool> violation     { false };
    std::atomic<int>  writer_completions{ 0 };
    std::atomic<int>  reader_completions{ 0 };

    static constexpr int reader_threads = 6;
    static constexpr int writer_threads = 3;
    static constexpr int iterations     = 500;

    std::vector<std::thread> threads;
    threads.reserve( reader_threads + writer_threads );

    for ( int t{ 0 }; t < reader_threads; ++t )
    {
        threads.emplace_back( [&]
        {
            for ( int i{ 0 }; i < iterations; ++i )
            {
                m.acquire_ro();
                if ( writer_active.load( std::memory_order_acquire ) )
                {
                    violation = true;
                }
                active_readers.fetch_add( 1, std::memory_order_acq_rel );
                std::this_thread::yield();
                active_readers.fetch_sub( 1, std::memory_order_acq_rel );
                m.release_ro();
                ++reader_completions;
            }
        } );
    }
    for ( int t{ 0 }; t < writer_threads; ++t )
    {
        threads.emplace_back( [&]
        {
            for ( int i{ 0 }; i < iterations; ++i )
            {
                m.acquire_rw();
                if ( writer_active.exchange( true, std::memory_order_acq_rel ) )
                {
                    violation = true; // a second concurrent writer
                }
                if ( active_readers.load( std::memory_order_acquire ) != 0 )
                {
                    violation = true; // a writer concurrent with a reader
                }
                writer_active.store( false, std::memory_order_release );
                m.release_rw();
                ++writer_completions;
            }
        } );
    }

    for ( auto & th : threads )
    {
        th.join();
    }

    EXPECT_FALSE( violation.load() );
    EXPECT_EQ( reader_completions.load(), reader_threads * iterations );
    EXPECT_EQ( writer_completions.load(), writer_threads * iterations );
    EXPECT_FALSE( m.is_locked() );
}

// Sustained read churn (readers re-acquire back to back, so the reader count keeps
// passing through zero) must neither starve a writer nor break exclusion: the
// writer needs a fixed number of acquisitions within a bounded time.
TYPED_TEST( FutexOnlyContract, WriterProgressesUnderReaderChurn )
{
    TypeParam m;
    std::atomic<bool> stop            { false };
    std::atomic<bool> violation       { false };
    std::atomic<bool> writer_active   { false };
    std::atomic<int>  active_readers  { 0 };
    std::atomic<int>  reader_rounds   { 0 };

    static constexpr int reader_threads = 6;
    static constexpr int writes_wanted  = 50;

    std::vector<std::thread> readers;
    readers.reserve( reader_threads );
    for ( int t{ 0 }; t < reader_threads; ++t )
    {
        readers.emplace_back( [&]
        {
            while ( !stop.load( std::memory_order_relaxed ) )
            {
                m.acquire_ro();
                if ( writer_active.load( std::memory_order_acquire ) )
                {
                    violation = true;
                }
                active_readers.fetch_add( 1, std::memory_order_acq_rel );
                active_readers.fetch_sub( 1, std::memory_order_acq_rel );
                m.release_ro();
                reader_rounds.fetch_add( 1, std::memory_order_relaxed );
                std::this_thread::yield();
            }
        } );
    }

    while ( reader_rounds.load( std::memory_order_relaxed ) < 1000 ) // let the churn get going first
    {
        std::this_thread::yield();
    }
    auto const deadline{ std::chrono::steady_clock::now() + std::chrono::seconds{ 60 } };
    int writes{ 0 };
    while ( writes != writes_wanted && std::chrono::steady_clock::now() < deadline )
    {
        m.acquire_rw();
        writer_active.store( true, std::memory_order_release );
        if ( active_readers.load( std::memory_order_acquire ) != 0 )
        {
            violation = true;
        }
        writer_active.store( false, std::memory_order_release );
        m.release_rw();
        ++writes;
    }
    stop = true;
    for ( auto & reader : readers )
    {
        reader.join();
    }

    EXPECT_FALSE( violation.load() );
    EXPECT_EQ( writes, writes_wanted ) << "the writer starved behind the reader churn";
    EXPECT_FALSE( m.is_locked() );
}

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
