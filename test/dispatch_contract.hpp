//==============================================================================
// The calls that every shop gets from with_dispatch (fired_work.hpp), checked
// the same way on each: dispatch(), both forms of dispatch_lite() and, with
// PSI_SWEATER_WITH_OUTCOME=ON, dispatch_outcome(). (On libuv: call it on the
// loop thread.)
//==============================================================================
#pragma once

#include <psi/sweater/fired_work.hpp>

#include <gtest/gtest.h>

#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::sweater::test
{
//------------------------------------------------------------------------------

inline int returns_seven() noexcept { return 7; }

// call( work ) hands the work to a shop and returns what the work returned.
template <typename Call>
void check_results( Call const & call )
{
    EXPECT_EQ( call( []() noexcept { return 42; } ), 42 );
    EXPECT_EQ( call( returns_seven ), 7 );
    EXPECT_EQ( *call( [ p = std::make_unique<int>( 5 ) ]() mutable noexcept { return std::move( p ); } ), 5 );
    EXPECT_EQ( call( [ calls = 0 ]() mutable noexcept { return ++calls; } ), 1 );
    EXPECT_THROW( call( []() -> int { throw std::runtime_error{ "boom" }; } ), std::runtime_error );

    auto const kept{ [ value = 3 ]() noexcept { return value; } };
    EXPECT_EQ( call( kept ), 3 );

    bool ran{ false };
    call( [ &ran ]() noexcept { ran = true; } );
    EXPECT_TRUE( ran );
}

template <typename Shop>
void check_dispatch( Shop & shop )
{
    check_results( [ &shop ]( auto && work ) -> decltype( auto ) { return shop.dispatch     ( std::forward<decltype( work )>( work ) ).get(); } );
    check_results( [ &shop ]( auto && work ) -> decltype( auto ) { return shop.dispatch_lite( std::forward<decltype( work )>( work ) ).get(); } );
    check_results( [ &shop ]( auto && work ) -> decltype( auto )
    {
        thrd_lite::result_slot<std::invoke_result_t<std::decay_t<decltype( work )> &>> slot;
        shop.dispatch_lite( slot, std::forward<decltype( work )>( work ) );
        return slot.get();
    } );

    // Work that returns a reference.
    int referred{ 1 };
    auto const refers{ [ &referred ]() noexcept -> int & { return referred; } };
    thrd_lite::result_slot<int &> slot;
    shop.dispatch_lite( slot, refers );
    slot.get() = 2;
    EXPECT_EQ( referred, 2 );
    shop.dispatch     ( refers ).get() = 3;
    EXPECT_EQ( referred, 3 );
    shop.dispatch_lite( refers ).get() = 4;
    EXPECT_EQ( referred, 4 );

#if PSI_SWEATER_HAS_OUTCOME
    auto const value  { shop.dispatch_outcome( []() noexcept { return 42; }                              ).get() };
    auto const nothing{ shop.dispatch_outcome( []() noexcept {}                                          ).get() };
    auto const failure{ shop.dispatch_outcome( []() -> int { throw std::runtime_error{ "boom" }; }       ).get() };
    ASSERT_TRUE( value.has_value() );
    EXPECT_EQ( value.value(), 42 );
    EXPECT_TRUE( nothing.has_value    () );
    EXPECT_TRUE( failure.has_exception() );
#endif // PSI_SWEATER_HAS_OUTCOME
}

// On a shop that refuses all work.
template <typename Shop>
void check_refused_dispatch( Shop & shop )
{
    auto const work{ []() noexcept { ADD_FAILURE() << "refused work ran"; return 1; } };
    EXPECT_THROW( static_cast<void>( shop.dispatch     ( work ).get() ), std::bad_alloc );
    EXPECT_THROW( static_cast<void>( shop.dispatch_lite( work ).get() ), std::bad_alloc );
    thrd_lite::result_slot<int> slot;
    shop.dispatch_lite( slot, work );
    EXPECT_THROW( static_cast<void>( slot.get() ), std::bad_alloc );
#if PSI_SWEATER_HAS_OUTCOME
    EXPECT_TRUE( shop.dispatch_outcome( work ).get().has_exception() );
#endif // PSI_SWEATER_HAS_OUTCOME
}

//------------------------------------------------------------------------------
} // namespace psi::sweater::test
//------------------------------------------------------------------------------
