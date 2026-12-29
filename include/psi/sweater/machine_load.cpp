////////////////////////////////////////////////////////////////////////////////
/// (c) Copyright Domagoj Saric.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
////////////////////////////////////////////////////////////////////////////////
#include "machine_load.hpp"

#include <algorithm>
#include <charconv>

#include <fcntl.h>
#include <unistd.h>
//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

machine_load::~machine_load() noexcept
{
    if ( file_ >= 0 )
        ::close( file_ );
}

bool machine_load::start( std::uint32_t const minimum_threads, std::uint32_t const cpus, char const * const file ) noexcept
{
    stop();
    if ( !minimum_threads )
        return false; // before the file is touched: a running spread may be reading it
    if ( file_ >= 0 )
        ::close( file_ );
    file_ = ::open( file, O_RDONLY | O_CLOEXEC );
    cpus_ = cpus;
    next_look_.store( 0, std::memory_order_relaxed ); // the first spread looks
    auto const running{ running_threads() };
    if ( !running )
        return false;
    others_.store( running - 1, std::memory_order_relaxed ); // for a spread that starts before the first look has ended
    minimum_threads_.store( minimum_threads, std::memory_order_relaxed );
    return true;
}

bool machine_load::look_is_due( std::uint64_t const now_in_nanoseconds ) noexcept
{
    auto next{ next_look_.load( std::memory_order_relaxed ) };
    return ( now_in_nanoseconds >= next ) && next_look_.compare_exchange_strong( next, now_in_nanoseconds + nanoseconds_per_look, std::memory_order_relaxed );
}

void machine_load::look( std::uint32_t const own_threads ) noexcept
{
    auto const running{ running_threads() };
    if ( running )
        others_.store( running - std::min( running, own_threads ), std::memory_order_relaxed );
    else
        stop();
}

thrd_lite::hardware_concurrency_t machine_load::allowed_workers( thrd_lite::hardware_concurrency_t const wanted, std::uint32_t const busy ) const noexcept
{
    auto const minimum{ minimum_threads_.load( std::memory_order_relaxed ) };
    if ( !minimum )
        return wanted;
    auto const others{ others_.load( std::memory_order_relaxed ) };
    auto const few   { others < minimum };
    auto const idle  { cpus_ - std::min( cpus_, others + ( few ? 1 : busy ) ) };
    return static_cast<thrd_lite::hardware_concurrency_t>( std::min<std::uint32_t>( wanted, std::max( minimum - 1, few ? idle : idle / 2 ) ) );
}

// "0.20 0.18 0.12 1/80 11206": the load of the last 1, 5 and 15 minutes, the
// threads that run or wait for a CPU / all threads, the newest process.
std::uint32_t machine_load::parse_running_threads( std::string_view text ) noexcept
{
    for ( auto field{ 0 }; field != 3; ++field )
    {
        auto const space{ text.find( ' ' ) };
        if ( space == text.npos )
            return 0;
        text.remove_prefix( space + 1 );
    }
    std::uint32_t running{ 0 };
    auto const end{ std::from_chars( text.data(), text.data() + text.size(), running ).ptr };
    return ( ( end != text.data() + text.size() ) && ( *end == '/' ) ) ? running : 0; // the whole number was there
}

std::uint32_t machine_load::running_threads() const noexcept
{
    char text[ 64 ];
    auto const size{ ::pread( file_, text, sizeof( text ), 0 ) };
    return ( size > 0 ) ? parse_running_threads( { text, static_cast<std::size_t>( size ) } ) : 0;
}

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
