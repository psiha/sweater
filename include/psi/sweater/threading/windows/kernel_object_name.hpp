////////////////////////////////////////////////////////////////////////////////
///
/// \file kernel_object_name.hpp
/// ----------------------------
///
/// (c) Copyright Domagoj Saric 2026.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
///  See http://www.boost.org for most recent version.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
#include <boost/assert.hpp>

#include <cstdint>

#include <windows.h>
#include <bcrypt.h>
//------------------------------------------------------------------------------

// The namespace of the kernel objects behind the process shared primitives
// (windows/futex.cpp, windows/robust_mutex.cpp). Local\ reaches the processes
// of one logon session. Processes in different sessions (a service and a
// desktop application) need Global\, which in turn needs
// SeCreateGlobalPrivilege in the process that creates the object.
#ifndef PSI_THRD_LITE_KERNEL_OBJECT_NAMESPACE
#define PSI_THRD_LITE_KERNEL_OBJECT_NAMESPACE L"Local\\"
#endif
//------------------------------------------------------------------------------
namespace psi::thrd_lite::detail
{
//------------------------------------------------------------------------------

// A process shared object names its kernel objects with 64 random bits, drawn
// by the process that constructs it. Two objects get the same name with a
// probability of about n^2/2^65 for n live objects.
inline std::uint64_t new_kernel_object_id() noexcept
{
    std::uint64_t id;
    BOOST_VERIFY( BCRYPT_SUCCESS( ::BCryptGenRandom( nullptr, reinterpret_cast<PUCHAR>( &id ), sizeof( id ), BCRYPT_USE_SYSTEM_PREFERRED_RNG ) ) );
    return id;
}

// <namespace>psi.thrd_lite.<kind>.<id as 16 hex digits>[.<generation as 8 hex digits>]
class kernel_object_name
{
public:
    kernel_object_name( wchar_t const kind, std::uint64_t const id ) noexcept
    {
        auto p_char{ append( name_, PSI_THRD_LITE_KERNEL_OBJECT_NAMESPACE L"psi.thrd_lite." ) };
        *p_char++ = kind;
        *p_char++ = L'.';
        p_char = append_hex( p_char, id, 16 );
        *p_char = 0;
        end_ = p_char;
    }
    kernel_object_name( wchar_t const kind, std::uint64_t const id, std::uint32_t const generation ) noexcept
        : kernel_object_name( kind, id )
    {
        *end_++ = L'.';
        end_ = append_hex( end_, generation, 8 );
        *end_ = 0;
    }

    operator wchar_t const * () const noexcept { return name_; }

private:
    static wchar_t * append( wchar_t * p_target, wchar_t const * p_source ) noexcept
    {
        while ( *p_source ) *p_target++ = *p_source++;
        return p_target;
    }
    static wchar_t * append_hex( wchar_t * p_target, std::uint64_t const value, unsigned const digits ) noexcept
    {
        for ( auto digit{ digits }; digit--; )
            *p_target++ = L"0123456789abcdef"[ ( value >> ( digit * 4 ) ) & 0xF ];
        return p_target;
    }

    wchar_t   name_[ 96 ];
    wchar_t * end_;
}; // class kernel_object_name

//------------------------------------------------------------------------------
} // namespace psi::thrd_lite::detail
//------------------------------------------------------------------------------
