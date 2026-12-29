////////////////////////////////////////////////////////////////////////////////
///
/// \file outcome_future.hpp
/// ------------------------
///
/// A third alternative to psi::thrd_lite::future (future.hpp) and
/// std::future: the completed value is a Boost.Outcome-family outcome<T>
/// (value / std::error_code / std::exception_ptr) instead of a value the
/// consumer retrieves via a throwing get(). outcome_future<T>::get() itself
/// is noexcept -- the consumer checks has_value()/has_exception() (or
/// error()) on the returned outcome<T> instead of wrapping get() in a
/// try/catch. The producer side still catches whatever the scheduled work
/// throws (outcome_promise::run()) -- this changes who is FORCED to deal
/// with exceptions at the API boundary, not whether exceptions exist in the
/// implementation.
///
/// Peer to thrd_lite::future, not a replacement: the same promise and future
/// with another storage for the result.
///
/// Only compiled when PSI_SWEATER_WITH_OUTCOME=ON at CMake configure time
/// (sweater.cmake) -- opt-in, since it pulls in an Outcome dependency
/// (standalone ned14/outcome via CPM by default, or an existing Boost::boost
/// target's boost/outcome.hpp with PSI_SWEATER_OUTCOME_STANDALONE=OFF; see
/// sweater.cmake's Outcome block).
////////////////////////////////////////////////////////////////////////////////
#pragma once
//------------------------------------------------------------------------------
#ifndef PSI_SWEATER_HAS_OUTCOME
#error "psi/sweater/threading/outcome_future.hpp requires PSI_SWEATER_WITH_OUTCOME=ON at CMake configure time (see sweater.cmake)"
#endif
//------------------------------------------------------------------------------
#if PSI_SWEATER_OUTCOME_STANDALONE
#include <outcome.hpp>
#else
#include <boost/outcome.hpp>
#endif

#include "future.hpp"

#include <boost/assert.hpp>

#include <exception>
#include <optional>
#include <type_traits>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

namespace detail
{
#if PSI_SWEATER_OUTCOME_STANDALONE
    namespace outcome_ns = OUTCOME_V2_NAMESPACE;
#else
    namespace outcome_ns = BOOST_OUTCOME_V2_NAMESPACE;
#endif
} // namespace detail

/// outcome<T>: value, OR std::error_code, OR std::exception_ptr (all three
/// slots coexist -- unlike result<T>, which is strictly value-or-one-error).
/// This is what run()'s caught exceptions and any future error-code-
/// returning work land in.
template <typename T>
using outcome_result = detail::outcome_ns::outcome<T>;

namespace detail
{
    // The result of one piece of work, as an outcome.
    template <typename T>
    class outcome_storage
    {
    public:
        using result_t = outcome_result<T>;

        // Accepts anything outcome_result<T> is constructible from -- a plain
        // value, a std::exception_ptr, an already-built outcome_result<T>...
        // -- with one special case: outcome_result<void> has no default
        // constructor (Outcome spells void success as success(), not {}),
        // so a bare set_value() (T=void, no args -- the same call shape
        // promise<void>::set_value() accepts) is routed there.
        template <typename ... Args>
        void store_value( Args && ... args ) noexcept
        (
            ( std::is_void_v<T> && sizeof...( Args ) == 0 ) ||
            std::is_nothrow_constructible_v<outcome_result<T>, Args && ...>
        )
        {
            BOOST_ASSERT( !result_ );
            if constexpr ( std::is_void_v<T> && sizeof...( Args ) == 0 )
                result_.emplace( outcome_ns::success() );
            else
                result_.emplace( std::forward<Args>( args ) ... );
        }

        void store_exception( std::exception_ptr p ) noexcept { store_value( std::move( p ) ); }

        outcome_result<T> take() noexcept
        {
            BOOST_ASSERT( result_ );
            return std::move( *result_ );
        }

    private:
        std::optional<outcome_result<T>> result_;
    }; // class outcome_storage
} // namespace detail

/// Producer side: a promise whose set_value() accepts what outcome_result<T>
/// is constructible from, a std::exception_ptr included.
template <typename T> using outcome_promise = promise<T, detail::outcome_storage<T>>;

/// Consumer side: a future whose get() is noexcept and returns an
/// outcome_result<T>, which carries the exception.
template <typename T> using outcome_future  = future <T, detail::outcome_storage<T>>;

/// Constructs a single-use promise/future pair sharing one heap-allocated
/// slot (see future.hpp).
template <typename T>
[[ nodiscard ]] std::pair<outcome_promise<T>, outcome_future<T>> make_outcome_promise_future() { return outcome_future<T>::make(); }

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
