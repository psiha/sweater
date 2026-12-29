////////////////////////////////////////////////////////////////////////////////
///
/// \file mpmc_moodycamel.hpp
/// -------------------------
///
/// MoodyCamel based implementation of the queue backend for the generic
/// sweater implementation.
///
/// Copyright (c) Domagoj Saric 2017 - 2021.
///
/// Use, modification and distribution is subject to the
/// Boost Software License, Version 1.0.
/// (See accompanying file LICENSE_1_0.txt or copy at
/// http://www.boost.org/LICENSE_1_0.txt)
///
/// For more information, see http://www.boost.org
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
// https://svn.boost.org/trac/boost/ticket/12880
#if defined( _WIN64 ) || defined( __APPLE__ ) || defined( __aarch64__ ) || defined( __LP64__ )
#   define PSI_SWEATER_AUX_ALIGNED_MALLOC
#endif

#ifdef _MSC_VER
#    pragma warning( push )
#    pragma warning( disable : 4127 ) // Conditional expression is constant @ concurrentqueue.h 775
#endif // _MSC_VER
#if !__has_include( <concurrentqueue/concurrentqueue.h> )
#   error "The project's own concurrentqueue target does not offer <concurrentqueue/concurrentqueue.h>: keep the headers in a directory named concurrentqueue and add its parent to the include directories of the target."
#endif
#include <concurrentqueue/concurrentqueue.h>
#ifdef _MSC_VER
#   pragma warning( pop )
#endif // _MSC_VER

#ifndef PSI_SWEATER_AUX_ALIGNED_MALLOC
#include <boost/align/aligned_alloc.hpp>
#endif // PSI_SWEATER_AUX_ALIGNED_MALLOC

#include <boost/config.hpp>

#include <cstdint>
#include <exception>
#include <new>
#include <type_traits>

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif // Apple
//------------------------------------------------------------------------------
namespace psi::sweater::queues
{
//------------------------------------------------------------------------------

template <typename Work>
class mpmc_moodycamel
{
private:
    struct queue_traits : moodycamel::ConcurrentQueueDefaultTraits
    {
	    using size_t  = std::uint32_t;
	    using index_t = std::uint32_t;

	    static constexpr size_t EXPLICIT_INITIAL_INDEX_SIZE = 4;
	    static constexpr size_t IMPLICIT_INITIAL_INDEX_SIZE = 4;

        static constexpr size_t INITIAL_IMPLICIT_PRODUCER_HASH_SIZE = 16;

        static constexpr size_t EXPLICIT_CONSUMER_CONSUMPTION_QUOTA_BEFORE_ROTATE = 128;
        // With a limit, fire_and_forget() fails once a worker's sub-queue is
        // full, which happens when all workers stay busy. Desktops and servers
        // keep moodycamel's practically unlimited default. Android and Apple's
        // embedded systems keep the limit to bound the memory of the queue.
#   if defined( __ANDROID__ ) || ( defined( __APPLE__ ) && !TARGET_OS_OSX )
        static constexpr size_t MAX_SUBQUEUE_SIZE = 4096;
#   endif

#   ifndef PSI_SWEATER_AUX_ALIGNED_MALLOC
        static void * malloc( std::size_t   const size ) noexcept { return boost::alignment::aligned_alloc( 16, size ); }
        static void   free  ( void        * const ptr  ) noexcept { return boost::alignment::aligned_free ( ptr      ); }
#   endif // PSI_SWEATER_AUX_ALIGNED_MALLOC
    }; // struct queue_traits

    using work_queue = moodycamel::ConcurrentQueue<Work, queue_traits>;

public:
    using consumer_token_t = typename work_queue::consumer_token_t;
    using producer_token_t = typename work_queue::producer_token_t;

    template <typename Functor, typename ... Token>
    bool enqueue( Functor && functor, Token const & ... token ) { return queue_.enqueue( token..., std::forward<Functor>( functor ) ); }

    template <typename ... Token>
    bool dequeue( Work & work, Token & ... token ) noexcept( std::is_nothrow_move_assignable<Work>::value ) { return queue_.try_dequeue( token..., work ); }

    bool dequeue_from_producer( Work & work, producer_token_t & token ) noexcept( std::is_nothrow_move_assignable<Work>::value ) { return queue_.try_dequeue_from_producer( token, work ); }

    consumer_token_t consumer_token() noexcept { return consumer_token_t( queue_ ); }
    // Without memory for the producer moodycamel returns a token that must not be
    // used.
    producer_token_t producer_token()
    {
        producer_token_t token( queue_ );
        if ( !token.valid() )
#       ifdef BOOST_NO_EXCEPTIONS
            std::terminate();
#       else
            throw std::bad_alloc();
#       endif
        return token;
    }

    auto empty() const noexcept { return depth() == 0; }
    auto depth() const noexcept { return queue_.size_approx(); }

private:
    work_queue queue_;
}; // class mpmc_moodycamel

//------------------------------------------------------------------------------
} // namespace psi::sweater::queues
//------------------------------------------------------------------------------

#undef PSI_SWEATER_AUX_ALIGNED_MALLOC

