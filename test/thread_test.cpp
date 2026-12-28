//==============================================================================
// psi::thrd_lite::thread (thread.hpp): what happens to the functor of a thread,
// also when the thread cannot be created.
//==============================================================================

#include <psi/sweater/threading/thread.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>

#ifdef SWEATER_TEST_WRAPS_PTHREAD_CREATE
#include <cerrno>
#include <cstdlib>

#include <pthread.h>
#include <unistd.h>
#endif
//------------------------------------------------------------------------------
#ifdef SWEATER_TEST_WRAPS_PTHREAD_CREATE
namespace { std::atomic<int> creation_error{ 0 }; }

extern "C" int __real_pthread_create( pthread_t *, pthread_attr_t const *, void * ( * )( void * ), void * );
extern "C" int __wrap_pthread_create( pthread_t * const p_thread, pthread_attr_t const * const p_attributes, void * ( * const start )( void * ), void * const argument )
{
    int const error{ creation_error };
    return error ? error : __real_pthread_create( p_thread, p_attributes, start, argument );
}
#endif
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

namespace
{
    std::atomic<int> functors{ 0 };
    std::atomic<int> runs    { 0 };

    // Counts its live objects. `size` bytes, not trivially copyable.
    template <std::size_t size, bool nothrow_copy = true>
    struct counted
    {
        counted(                 ) noexcept                 { ++functors; }
        counted( counted const & ) noexcept( nothrow_copy ) { ++functors; }
       ~counted(                 ) noexcept                 { --functors; }

        void operator()() const noexcept { ++runs; }

        unsigned char data[ size ]{};
    }; // struct counted

    template <typename Functor>
    void check_functor()
    {
        functors = 0;
        runs     = 0;
        {
            Functor const functor;
            thread t;
            t = functor; // an lvalue: the thread runs a copy
            t.join();
            EXPECT_EQ( functors, 1 );
            t = Functor{};
            t.join();
            EXPECT_EQ( functors, 1 );
        }
        EXPECT_EQ( functors, 0 );
        EXPECT_EQ( runs    , 2 );
    }
} // anonymous namespace

TEST( Thread, DestroysItsFunctor )
{
    check_functor<counted<1                 >>();
    check_functor<counted<sizeof( void * )  >>();
    check_functor<counted<100               >>();
    check_functor<counted<100, false        >>();
}

TEST( Thread, RunsAnLvalueThatFitsAPointer )
{
    int value{ 0 };
    auto const functor{ [ &value ]() noexcept { value = 42; } };
    thread t;
    t = functor;
    t.join();
    EXPECT_EQ( value, 42 );
}

TEST( Thread, RunsAMoveOnlyFunctor )
{
    std::atomic<int> value{ 0 };
    thread t;
    t = [ &value, number = std::make_unique<int>( 42 ) ]() noexcept { value = *number; };
    t.join();
    EXPECT_EQ( value, 42 );
}

TEST( Thread, SurvivesAMoveToItself )
{
    std::atomic<bool> ran{ false };
    thread t;
    t = [ &ran ]() noexcept { ran = true; };
    auto & same{ t };
    t = std::move( same );
    ASSERT_TRUE( t.joinable() );
    t.join();
    EXPECT_TRUE( ran );
}

#ifdef SWEATER_TEST_WRAPS_PTHREAD_CREATE
// A thread that cannot be created is an exception for the caller, whatever the size
// of the functor, and the functor is destroyed. In a process of its own with a time
// limit, because the failure of this is a hang.
TEST( ThreadDeathTest, AThreadThatCannotBeCreatedIsReported )
{
    auto const is_reported{ []<typename Functor>( std::type_identity<Functor> )
    {
        functors = 0;
        thread t;
        try
        {
            t = Functor{};
            return false;
        }
        catch ( std::runtime_error const & )
        {
            return !t.joinable() && ( functors == 0 );
        }
    } };
    EXPECT_EXIT
    (
        {
            ::alarm( 10 );
            creation_error = EAGAIN;
            auto const succeeded
            {
                is_reported( std::type_identity<counted<1         >>{} ) &&
                is_reported( std::type_identity<counted<100       >>{} ) &&
                is_reported( std::type_identity<counted<100, false>>{} )
            };
            std::_Exit( succeeded ? 0 : 1 );
        },
        ::testing::ExitedWithCode( 0 ), ""
    );
}

// The system's own error is reported, also one other than "no more threads".
TEST( Thread, ReportsTheErrorOfTheSystem )
{
    thread t;
    for ( auto const error : { EAGAIN, EPERM, EINVAL } )
    {
        creation_error = error;
        auto const reported{ t.start_with_error( []() noexcept {} ) };
        creation_error = 0;
        EXPECT_EQ( reported, error );
        EXPECT_FALSE( t.joinable() );
    }
}
#endif // SWEATER_TEST_WRAPS_PTHREAD_CREATE

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
