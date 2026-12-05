////////////////////////////////////////////////////////////////////////////////
///
/// \file interleave.hpp
/// --------------------
///
/// Interleaved lookups: many independent lookups on ONE thread, each a
/// coroutine that prefetches the next line it needs and lets the others run
/// while the line arrives. No pool and no other thread is involved.
///
/// Copyright (c) Domagoj Saric.
///
///  Use, modification and distribution is subject to the
///  Boost Software License, Version 1.0.
///  (See accompanying file LICENSE_1_0.txt or copy at
///  http://www.boost.org/LICENSE_1_0.txt)
///
/// For more information, see http://www.boost.org
///
////////////////////////////////////////////////////////////////////////////////
#pragma once

#include <bit>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <new>
#include <type_traits>
#include <utility>
#if defined( _MSC_VER ) && !defined( __clang__ )
#include <intrin.h>
#endif
//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

/// How to use it:
///
///     psi::sweater::interleave<16>( keys.size(), [ & ]( psi::sweater::interleaver & il, std::size_t const i ) -> psi::sweater::interleave_task
///     {
///         auto first{ data.begin() }; auto length{ data.size() };
///         while ( length > 1 )
///         {
///             auto const half{ length / 2 };
///             co_await il.prefetch( &first[ half - 1 ] ); // the others run while the line arrives
///             first   = ( first[ half - 1 ] < keys[ i ] ) ? first + half : first;
///             length -= half;
///         }
///         results[ i ] = first;
///     } );
///
/// The body is a coroutine of type interleave_task that takes the interleaver
/// by reference (any parameter will do, the first one is the usual place). Up
/// to G bodies are in flight at a time; when one finishes, the body of the
/// next index starts. Each co_await il.prefetch( p ) issues a prefetch of p
/// and switches to the body that has waited longest, whose own line was
/// prefetched G - 1 switches ago. A switch is a tail call (symmetric
/// transfer), and the frames of the bodies come from G slots in the stack
/// frame of interleave() itself, so a lookup allocates nothing unless its
/// frame is larger than FrameBytes (then it comes from the heap).
///
/// When it pays: when the lookups are chains of dependent loads (binary
/// search, tree descent, hash chains) over data that does not fit in the
/// near caches. A switch costs a few nanoseconds, so over data that sits in
/// the L1 or L2 cache the plain loop is faster; and a hand written group
/// prefetch (all G lookups in lock step) is faster still when every lookup
/// takes the same number of steps. Pass enabled = false below a size
/// threshold: the bodies then run one after another and every co_await
/// continues at once (measure the threshold on the target machine, and
/// compare with the faster of a branchy and a branch free plain loop).
/// Sources: G. Nishanov, "Nano-coroutines to the Rescue!" (CppCon 2018);
/// G. Psaropoulos et al., PVLDB 11(2), 2017; C. Jonathan et al., PVLDB
/// 11(11), 2018.
///
/// Rules: the bodies run on the calling thread only. A body must not throw
/// (an exception terminates) and must not await anything but il.prefetch()
/// and il.yield().

class interleaver;

/// Runs body( interleaver &, index ) for every index in [0, count) on the
/// calling thread, with up to G bodies in flight (see above).
template <std::uint32_t G, std::size_t FrameBytes = 256, typename Body>
void interleave( std::size_t count, Body && body, bool enabled = true ) noexcept;

class interleave_task
{
public:
    struct promise_type;
    using handle = std::coroutine_handle<promise_type>;

    explicit interleave_task( handle const h ) noexcept : coroutine_{ h } {}
    interleave_task( interleave_task && other ) noexcept : coroutine_{ std::exchange( other.coroutine_, {} ) } {}
    interleave_task( interleave_task const & ) = delete;
   ~interleave_task() noexcept { if ( coroutine_ ) coroutine_.destroy(); } // a body that was never started

    handle release() noexcept { return std::exchange( coroutine_, {} ); }

private:
    handle coroutine_;
}; // class interleave_task

class interleaver
{
public:
    // The awaitable of prefetch() and yield(). It is one pointer: the
    // prefetch is issued when it is made, so that only the interleaver has to
    // be kept in the frame across the switch (an awaiter that also kept the
    // address made each switch about 8 ns slower on an Apple M4, where the
    // two were stored as a pair and one of them reloaded at once).
    struct [[ nodiscard ]] switch_awaiter
    {
        bool await_ready() const noexcept { return !il.enabled_; }
        std::coroutine_handle<> await_suspend( std::coroutine_handle<> const current ) const noexcept
        {
            il.push( current );
            return il.pop();
        }
        static void await_resume() noexcept {}

        interleaver & il;
    }; // struct switch_awaiter

    /// Prefetches the line at p and lets the other bodies run.
    switch_awaiter prefetch( void const * const p ) noexcept
    {
        prefetch_line( p );
        return { *this };
    }
    /// Prefetches lines lines from p on (a node larger than one line).
    switch_awaiter prefetch( void const * const p, std::uint32_t const lines ) noexcept
    {
        for ( std::uint32_t line{ 0 }; line < lines; ++line )
            prefetch_line( static_cast<char const *>( p ) + line * 64 );
        return { *this };
    }
    /// Lets the other bodies run (after a prefetch issued some other way).
    switch_awaiter yield() noexcept { return { *this }; }

    bool enabled() const noexcept { return enabled_; }

private:
    template <std::uint32_t G, std::size_t FrameBytes, typename Body>
    friend void interleave( std::size_t, Body &&, bool ) noexcept;

    static void prefetch_line( void const * const p ) noexcept
    {
#   if defined( __GNUC__ ) || defined( __clang__ )
        __builtin_prefetch( p );
#   elif defined( _M_X64 ) || defined( _M_IX86 )
        _mm_prefetch( static_cast<char const *>( p ), _MM_HINT_T0 );
#   elif defined( _M_ARM64 )
        __prefetch( p );
#   endif
    }
    friend interleave_task::promise_type;

    // A slot of the frame storage: a header that says where the frame came
    // from, then the frame.
    struct alignas( std::max_align_t ) slot_header { interleaver * owner; void * next_free; };

    interleaver( std::coroutine_handle<> * const ring, std::uint32_t const ring_mask, bool const enabled ) noexcept
        : ring_{ ring }, ring_mask_{ ring_mask }, enabled_{ enabled } {}

    void push( std::coroutine_handle<> const h ) noexcept { ring_[ head_++ & ring_mask_ ] = h; }
    std::coroutine_handle<> pop() noexcept { return ring_[ tail_++ & ring_mask_ ]; }
    bool empty() const noexcept { return head_ == tail_; }

    void * allocate( std::size_t const size ) noexcept
    {
        slot_header * header;
        if ( ( size <= frame_bytes_ ) && free_ )
        {
            header = static_cast<slot_header *>( free_ );
            free_  = header->next_free;
            header->owner = this;
        }
        else
        {
            header = static_cast<slot_header *>( ::operator new( sizeof( slot_header ) + size, std::nothrow ) );
            if ( !header )
                std::terminate();
            header->owner = nullptr;
        }
        return header + 1;
    }
    static void deallocate( void * const frame ) noexcept
    {
        auto const header{ static_cast<slot_header *>( frame ) - 1 };
        if ( auto const owner{ header->owner } )
        {
            header->next_free = owner->free_;
            owner->free_      = header;
        }
        else
        {
            ::operator delete( header );
        }
    }

    std::coroutine_handle<> * ring_      ;
    std::uint32_t             ring_mask_ ;
    std::uint32_t             head_      { 0 };
    std::uint32_t             tail_      { 0 };
    std::uint32_t             in_flight_ { 0 };
    void                    * free_      { nullptr };
    std::size_t               frame_bytes_{ 0 };
    bool                      enabled_   ;
}; // class interleaver

struct interleave_task::promise_type
{
    // Whatever the parameters of the body (a lambda's object comes first),
    // the frame comes from the slots of the interleaver among them.
    template <typename ... Args>
    static void * operator new( std::size_t const size, Args & ... args ) noexcept
    {
        interleaver * p_il{ nullptr };
        ( ( p_il = find( p_il, args ) ), ... );
        static_assert( ( std::is_same_v<std::remove_cvref_t<Args>, interleaver> || ... ), "the body takes the interleaver as a parameter" );
        return p_il->allocate( size );
    }
    static void operator delete( void * const frame ) noexcept { interleaver::deallocate( frame ); }
    static interleave_task get_return_object_on_allocation_failure() noexcept { std::terminate(); }

    interleave_task get_return_object() noexcept { return interleave_task{ handle::from_promise( *this ) }; }
    static std::suspend_always initial_suspend() noexcept { return {}; }
    static std::suspend_never  final_suspend  () noexcept { return {}; } // the frame goes back to its slot, and the interleaver starts the next body
    static void return_void() noexcept {}
    [[ noreturn ]] static void unhandled_exception() noexcept { std::terminate(); }

private:
    template <typename T>
    static interleaver * find( interleaver * const found, T & arg ) noexcept
    {
        if constexpr ( std::is_same_v<std::remove_cv_t<T>, interleaver> ) return const_cast<interleaver *>( &arg );
        else                                                               return found;
    }
}; // struct interleave_task::promise_type

template <std::uint32_t G, std::size_t FrameBytes, typename Body>
void interleave( std::size_t const count, Body && body, bool const enabled ) noexcept
{
    static_assert( G >= 1 );
    constexpr std::uint32_t ring_size{ std::bit_ceil( G ) };
    std::coroutine_handle<> ring[ ring_size ];
    constexpr std::size_t slot_size{ ( sizeof( interleaver::slot_header ) + FrameBytes + alignof( std::max_align_t ) - 1 ) & ~( alignof( std::max_align_t ) - 1 ) };
    alignas( std::max_align_t ) std::byte frames[ G * slot_size ];

    interleaver il{ ring, ring_size - 1, enabled };
    il.frame_bytes_ = slot_size - sizeof( interleaver::slot_header );
    for ( std::uint32_t slot{ G }; slot-- > 0; )
    {
        auto const header{ reinterpret_cast<interleaver::slot_header *>( frames + slot * slot_size ) };
        header->next_free = il.free_;
        il.free_          = header;
    }

    std::uint32_t const in_flight_limit{ enabled ? G : 1U };
    std::size_t next{ 0 };
    for ( ; ; )
    {
        // Each body that finishes returns here: its frame went back to its
        // slot, and the next index starts in its place.
        while ( ( il.in_flight_ < in_flight_limit ) && ( next < count ) )
        {
            il.push( body( il, next++ ).release() );
            ++il.in_flight_;
        }
        if ( il.empty() )
            break;
        // The bodies switch among themselves (each switch a tail call), so
        // this returns once one of them has finished, and only then.
        il.pop().resume();
        --il.in_flight_;
    }
}

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
