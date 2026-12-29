////////////////////////////////////////////////////////////////////////////////
///
/// \file future.hpp
/// ----------------
///
/// A one-shot promise/future pair, the thrd_lite counterpart to
/// std::promise/std::future: completion is signaled through
/// psi::thrd_lite::semaphore (the futex-backed primitive already used for
/// worker wake-up elsewhere in this library) instead of std::promise's own
/// internally heap-allocated shared state plus mutex/condvar.
///
/// The shared slot IS refcounted -- exactly two owners, promise and future,
/// each releasing on destruction, the last one deleting it. This is not
/// incidental: psi::thrd_lite::semaphore::signal() keeps touching its own
/// memory (credits_, sleepers_ -- see futex_semaphore.cpp's design-doc
/// comment) *after* the point where a waiting wait() call can already
/// unblock and return to its caller, so a future that simply deleted the
/// slot the instant its own wait() returned could free memory a concurrent
/// signal() call was still reading -- exactly the reason std::promise/
/// std::future share ownership of their state too. The refcount here is a
/// single intrusive atomic<int> rather than a shared_ptr control block --
/// no weak_ptr, no type erasure, fixed at exactly two parties -- so this
/// stays meaningfully leaner than std::promise/std::future while remaining
/// correct.
///
/// Not thread-safe against concurrent use of the *same* promise or future
/// object from multiple threads -- exactly one thread drives each side, same
/// restriction as std::promise/std::future.
///
/// result_slot (below) is the variant without the heap slot: the caller keeps
/// the result in its own frame or object and outlives the work.
///
/// The design was inspired by Niall Douglas's lightweight future/promise work
/// of 2014 and 2015 (the expected_future prototype in Boost.Spinlock, which
/// became Boost.Monad).
////////////////////////////////////////////////////////////////////////////////
#pragma once
//------------------------------------------------------------------------------
#include "../detail/config.hpp"
#include "barrier.hpp"
#include "semaphore.hpp"

#include <boost/assert.hpp>
#include <boost/core/no_exceptions_support.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::thrd_lite
{
//------------------------------------------------------------------------------

/// Thrown by future::get()/wait() when the paired promise was destroyed
/// without ever calling set_value()/set_exception()/run() -- the thrd_lite
/// counterpart to std::future_error( std::future_errc::broken_promise ),
/// without pulling in <future> just for that one error type.
class broken_promise : public std::exception
{
public:
    [[ nodiscard ]] char const * what() const noexcept override { return "psi::thrd_lite: broken promise"; }
}; // class broken_promise

namespace detail
{
    // The value or the exception that one piece of work produced.
    template <typename T>
    class result_storage
    {
    public:
        using result_t = T; // what take() returns

        result_storage() noexcept = default;

        result_storage( result_storage const & ) = delete;
        result_storage & operator=( result_storage const & ) = delete;

        ~result_storage() noexcept { clear(); }

#   ifdef _MSC_VER
#       pragma warning( push )
#       pragma warning( disable : 4702 ) // a value type whose construction always throws leaves the store of the flag unreachable
#   endif
        template <typename ... Args>
        void store_value( Args && ... args ) noexcept( std::is_nothrow_constructible_v<T, Args && ...> )
        {
            BOOST_ASSERT( !has_value_ && !exception_ );
            if constexpr ( !std::is_void_v<T> )
            {
                if constexpr ( std::is_reference_v<T> )
                {
                    T result( std::forward<Args>( args ) ... );
                    ::new ( static_cast<void *>( &storage_ ) ) stored_t( std::addressof( result ) );
                }
                else
                {
                    ::new ( static_cast<void *>( &storage_ ) ) T( std::forward<Args>( args ) ... );
                }
            }
            has_value_ = true;
        }
#   ifdef _MSC_VER
#       pragma warning( pop )
#   endif

        void store_exception( std::exception_ptr p ) noexcept
        {
            BOOST_ASSERT( !has_value_ && !exception_ );
            exception_ = std::move( p );
        }

        // Moves the value out, or rethrows the exception.
        T take()
        {
            if ( exception_ ) [[ unlikely ]]
            {
                std::rethrow_exception( exception_ );
            }
            BOOST_ASSERT( has_value_ );
            if constexpr ( std::is_reference_v<T> )
            {
                return static_cast<T>( **std::launder( reinterpret_cast<stored_t *>( &storage_ ) ) );
            }
            else
            if constexpr ( !std::is_void_v<T> )
            {
                return std::move( *std::launder( reinterpret_cast<T *>( &storage_ ) ) );
            }
        }

        void clear() noexcept
        {
            if constexpr ( !std::is_void_v<T> && !std::is_reference_v<T> )
            {
                if ( has_value_ )
                {
                    std::launder( reinterpret_cast<T *>( &storage_ ) )->~T();
                }
            }
            has_value_ = false;
            exception_ = nullptr;
        }

    private:
        // A reference is stored as a pointer.
        using stored_t = std::conditional_t
        <
            std::is_void_v<T>, std::byte,
            std::conditional_t<std::is_reference_v<T>, std::remove_reference_t<T> *, T>
        >;

        std::exception_ptr              exception_;
        alignas( stored_t ) std::byte   storage_[ sizeof( stored_t ) ];
        bool                            has_value_{ false };
    }; // class result_storage

    // Invokes work, which produces a T, and gives what it returned or threw to
    // the target: a promise, a slot or the state behind a promise.
    template <typename T, typename Target, typename F>
    void set_result_of( Target & target, F && work ) noexcept
    {
        BOOST_TRY
        {
            if constexpr ( std::is_void_v<T> )
            {
                std::forward<F>( work )();
                target.set_value();
            }
            else
            {
                target.set_value( std::forward<F>( work )() );
            }
        }
        BOOST_CATCH( ... )
        {
            target.set_exception( std::current_exception() );
        }
        BOOST_CATCH_END
    }

    template <typename T, typename Storage>
    class future_state : Storage // a base, so that the flags below can take its tail padding
    {
    public:
        future_state() noexcept = default;

        template <typename ... Args>
        void set_value( Args && ... args ) noexcept( noexcept( std::declval<Storage &>().store_value( std::forward<Args>( args ) ... ) ) )
        {
            BOOST_ASSERT( !completed_ );
            this->store_value( std::forward<Args>( args ) ... );
            completed_ = true;
            completion_.signal();
        }

        void set_exception( std::exception_ptr p ) noexcept
        {
            BOOST_ASSERT( !completed_ );
            this->store_exception( std::move( p ) );
            completed_ = true;
            completion_.signal();
        }

        [[ nodiscard ]] bool completed() const noexcept { return completed_; }

        void wait() noexcept
        {
            if ( !waited_ )
            {
                completion_.wait();
                waited_ = true;
            }
        }

        typename Storage::result_t get() noexcept( noexcept( std::declval<Storage &>().take() ) )
        {
            wait();
            return this->take();
        }

        // Exactly two owners (promise + future), each releasing exactly once
        // on their own destruction -- see the file-level note for why this
        // has to be refcounted rather than singly owned by the future.
        void release() noexcept
        {
            if ( owners_.fetch_sub( 1, std::memory_order_acq_rel ) == 1 )
                delete this;
        }

    private:
        ~future_state() noexcept = default;

        std::atomic<std::uint8_t>       owners_   { 2 }; // fixed at exactly 2 (promise + future) -- packs with the bools below
        bool                            completed_{ false };
        bool                            waited_   { false };
        semaphore                       completion_;
    }; // class future_state
} // namespace detail

/// <VAR>Storage</VAR> keeps the result: the value or the exception, unless it is
/// outcome_future.hpp's.
template <typename T, typename Storage = detail::result_storage<T>> class future;

/// Producer side. Move-only.
template <typename T, typename Storage = detail::result_storage<T>>
class promise
{
public:
    promise() noexcept = default;

    promise( promise && other ) noexcept : p_state_{ other.p_state_ } { other.p_state_ = nullptr; }
    promise & operator=( promise && other ) noexcept
    {
        abandon();
        p_state_ = other.p_state_;
        other.p_state_ = nullptr;
        return *this;
    }
    promise( promise const & ) = delete;
    promise & operator=( promise const & ) = delete;

    ~promise() noexcept { abandon(); }

    template <typename ... Args>
    void set_value( Args && ... args ) noexcept( noexcept( std::declval<detail::future_state<T, Storage> &>().set_value( std::forward<Args>( args ) ... ) ) )
    {
        BOOST_ASSERT( p_state_ );
        p_state_->set_value( std::forward<Args>( args ) ... );
    }

    void set_exception( std::exception_ptr p ) noexcept
    {
        BOOST_ASSERT( p_state_ );
        p_state_->set_exception( std::move( p ) );
    }

    /// Convenience for the fire-and-forget-worker pattern: invoke work and
    /// route its result or exception into the paired future. Never throws --
    /// work's exception is captured, not propagated (the same contract every
    /// sweater dispatch()/fire_and_forget implementation already requires of
    /// the work it schedules).
    template <typename F>
    void run( F && work ) noexcept
    {
        BOOST_ASSERT( p_state_ );
        detail::set_result_of<T>( *p_state_, std::forward<F>( work ) );
    }

private:
    friend class future<T, Storage>;

    explicit promise( detail::future_state<T, Storage> & state ) noexcept : p_state_{ &state } {}

    // Dropped without ever completing (dispatch_lite() itself never does
    // this -- every implementation guarantees run() executes, or fails the
    // future explicitly; this is a safety net for direct make_promise_future()
    // misuse) -- fail the future instead of leaving its wait()/get() blocked
    // forever.
    void abandon() noexcept
    {
        if ( p_state_ )
        {
            if ( PSI_UNLIKELY( !p_state_->completed() ) )
                p_state_->set_exception( std::make_exception_ptr( broken_promise{} ) );
            p_state_->release();
        }
    }

    detail::future_state<T, Storage> * p_state_{ nullptr };
}; // class promise

/// Consumer side. Move-only. wait() may be called any number of times. get()
/// moves the value out, so a second call returns a moved-from value (an
/// exception is rethrown every time). Like std::future's, both must only ever
/// be called from a single thread.
template <typename T, typename Storage>
class future
{
public:
    future() noexcept = default;

    future( future && other ) noexcept : p_state_{ other.p_state_ } { other.p_state_ = nullptr; }
    future & operator=( future && other ) noexcept
    {
        release();
        p_state_ = other.p_state_;
        other.p_state_ = nullptr;
        return *this;
    }
    future( future const & ) = delete;
    future & operator=( future const & ) = delete;

    // Unlike std::future::~future() (which only blocks for the rare
    // std::async( launch::async ) case): this ALWAYS waits for completion
    // before releasing its share of the slot -- see the file-level note for
    // why release (not deletion outright) is what happens here.
    ~future() noexcept { release(); }

    [[ nodiscard ]] bool valid() const noexcept { return p_state_ != nullptr; }

    void wait() noexcept { BOOST_ASSERT( p_state_ ); p_state_->wait(); }

    typename Storage::result_t get() noexcept( noexcept( std::declval<Storage &>().take() ) ) { BOOST_ASSERT( p_state_ ); return p_state_->get(); }

    [[ nodiscard ]] static std::pair<promise<T, Storage>, future> make()
    {
        auto & state{ *new detail::future_state<T, Storage>() }; // owners_ starts at 2 (promise + future)
        promise<T, Storage> prom{ state };
        return { std::move( prom ), future{ state } };
    }

private:
    explicit future( detail::future_state<T, Storage> & state ) noexcept : p_state_{ &state } {}

    void release() noexcept
    {
        if ( p_state_ )
        {
            p_state_->wait();
            p_state_->release();
            p_state_ = nullptr;
        }
    }

    detail::future_state<T, Storage> * p_state_{ nullptr };
}; // class future

/// Constructs a single-use promise/future pair sharing one heap-allocated
/// slot (refcounted -- see the file-level note).
template <typename T>
[[ nodiscard ]] std::pair<promise<T>, future<T>> make_promise_future() { return future<T>::make(); }

/// The result of one piece of work, kept by the caller in its own frame or
/// object: handing work to a pool with a slot (shop::dispatch_lite( slot,
/// work )) allocates nothing for the result. The producer of the result holds
/// a pointer to the slot, so the slot does not move, and the caller must keep
/// it until the result has arrived: the destructor waits for that. A slot
/// takes one result at a time and can be reused once its result was taken.
///
/// The completion is a barrier of one arrival. Its arrive() touches only the
/// barrier's address after the count reaches zero (a futex wake by address,
/// or an unlock that the waiter waits for), so the waiter may destroy the slot
/// as soon as its wait returns, and no shared ownership is needed.
template <typename T>
class result_slot : detail::result_storage<T>
{
public:
    result_slot() noexcept = default;

    result_slot( result_slot const & ) = delete;
    result_slot & operator=( result_slot const & ) = delete;

    ~result_slot() noexcept { wait(); }

    /// Whether the expected result has arrived. Also true when no result is
    /// expected.
    [[ nodiscard ]] bool ready() const noexcept { return completion_.everyone_arrived(); }

    /// Waits until the expected result has arrived. Returns at once when none
    /// is expected.
    void wait() noexcept { completion_.wait(); }

    /// Waits for the result, and returns the value or rethrows the exception.
    T get()
    {
        wait();
        return this->take();
    }

    /// The producer's side. expect_result() comes first, on the consumer's
    /// side, before the slot is handed to the producer: it drops the previous
    /// result and makes wait() wait for a new one, which exactly one call of
    /// set_value(), set_exception() or run() then delivers.
    void expect_result() noexcept
    {
        BOOST_ASSERT_MSG( ready(), "The previous result has not arrived yet" );
        this->clear();
        completion_.initialize( 1 );
    }

    /// A throw from T's constructor arrives as the result.
    template <typename ... Args>
    void set_value( Args && ... args ) noexcept
    {
        BOOST_TRY
        {
            this->store_value( std::forward<Args>( args ) ... );
        }
        BOOST_CATCH( ... )
        {
            this->store_exception( std::current_exception() );
        }
        BOOST_CATCH_END
        completion_.arrive();
    }

    void set_exception( std::exception_ptr p ) noexcept
    {
        this->store_exception( std::move( p ) );
        completion_.arrive();
    }

    /// Invokes work and delivers what it returned or threw.
    template <typename F>
    void run( F && work ) noexcept { detail::set_result_of<T>( *this, std::forward<F>( work ) ); }

private:
    barrier completion_;
}; // class result_slot

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite
//------------------------------------------------------------------------------
