//==============================================================================
// Tests for the standalone psi::thrd_lite::promise/future pair and
// result_slot (future.hpp) -- independent of any sweater shop/dispatch() usage. The contract itself
// (shared with outcome_future_test.cpp) lives in future_contract_test.hpp as
// a gtest type-parameterized suite; this file just supplies the Kind and
// instantiates it.
//==============================================================================

#include "future_contract_test.hpp"

#include <psi/sweater/threading/future.hpp>

#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <stdexcept>
#include <thread>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

struct ThrdLiteFutureKind
{
    template <typename T> using future_type  = future<T>;
    template <typename T> using promise_type = promise<T>;

    template <typename T>
    static std::pair<promise_type<T>, future_type<T>> make() { return make_promise_future<T>(); }

    template <typename T>
    static T get_value( future_type<T> & f ) { return f.get(); } // throws on a failure state

    template <typename T>
    static void expect_exception( future_type<T> & f )
    {
        EXPECT_THROW( f.get(), std::exception ); // broken_promise / std::runtime_error both derive from it
    }
}; // struct ThrdLiteFutureKind

INSTANTIATE_TYPED_TEST_SUITE_P( ThrdLite, FutureContract, ThrdLiteFutureKind );

// A slot delivers a value, nothing or an exception, one result after another.
TEST( ResultSlot, DeliversOneResultAfterAnother )
{
    result_slot<int> number;
    EXPECT_TRUE( number.ready() ); // no result expected yet
    for ( int value{ 0 }; value < 3; ++value )
    {
        number.expect_result();
        EXPECT_FALSE( number.ready() );
        number.set_value( value );
        EXPECT_TRUE( number.ready() );
        EXPECT_EQ( number.get(), value );
    }
    number.expect_result();
    number.run( []() -> int { throw std::runtime_error{ "boom" }; } );
    EXPECT_THROW( number.get(), std::runtime_error );
    number.expect_result();
    number.run( []() noexcept { return 7; } );
    EXPECT_EQ( number.get(), 7 );

    result_slot<void> nothing;
    nothing.expect_result();
    nothing.run( []() noexcept {} );
    nothing.get();

    struct throwing_construction
    {
        explicit throwing_construction( int ) { throw std::runtime_error{ "construction" }; }
    };
    result_slot<throwing_construction> failed;
    failed.expect_result();
    failed.set_value( 1 ); // the throw of the constructor arrives as the result
    EXPECT_THROW( failed.get(), std::runtime_error );

    result_slot<std::unique_ptr<int>> owner;
    owner.expect_result();
    owner.set_value( std::make_unique<int>( 5 ) );
    EXPECT_EQ( *owner.get(), 5 );
}

// The slot's destructor waits for the result it expects.
TEST( ResultSlot, DestructorWaitsForTheResult )
{
    std::atomic<bool> completed{ false };
    {
        result_slot<void> slot;
        slot.expect_result();
        std::thread
        {
            [ &slot, &completed ]() noexcept
            {
                std::this_thread::sleep_for( std::chrono::milliseconds{ 20 } );
                completed.store( true, std::memory_order_release );
                slot.set_value();
            }
        }.detach();
    }
    EXPECT_TRUE( completed.load( std::memory_order_acquire ) );
}

// The consumer destroys each slot as soon as its result has arrived, and the
// next slot takes the same place on its stack, while the producer delivers
// the next result: the producer touches nothing of a slot after it delivered.
TEST( ResultSlot, TheConsumerDestroysTheSlotOnceTheResultArrived )
{
    constexpr int results{ 20'000 };
    std::atomic<result_slot<int> *> mailbox{ nullptr };
    std::thread producer
    {
        [ &mailbox ]() noexcept
        {
            for ( int value{ 0 }; value < results; ++value )
            {
                result_slot<int> * p_slot;
                while ( !( p_slot = mailbox.exchange( nullptr, std::memory_order_acquire ) ) )
                {
                    mailbox.wait( nullptr, std::memory_order_acquire );
                }
                p_slot->set_value( value );
            }
        }
    };
    for ( int value{ 0 }; value < results; ++value )
    {
        result_slot<int> slot;
        slot.expect_result();
        mailbox.store( &slot, std::memory_order_release );
        mailbox.notify_one();
        ASSERT_EQ( slot.get(), value );
    }
    producer.join();
}

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
